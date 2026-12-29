#include "TextureHandler.h"

#include <stb_image.h>
#include <bc7enc.h>
#include <rgbcx.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <format>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "AssetsManager.h"
#include "TextureStreaming.h"
#include "renderModule/DeviceLife.h"
#include "assetsModule/modelModule/ModelRelease.h"
#include "core/BinaryCache.h"
#include "core/FileSystem.h"
#include "rhi/GraphicsBackend.h"
#include "core/Engine.h"
#include "multithreading/Tasks.h"
#include "renderModule/DeviceThread.h"
#include "logsModule/logger.h"

using namespace AssetsModule;

bool Texture::isValid() const {
	return texture;
}

namespace {
	struct StbFree {
		void operator()(unsigned char* data) const { stbi_image_free(data); }
	};

	// A texture made from an image on the thread that read it (the RHI makes from any thread): let go of with the image
	// unless taken.
	class MadeTexture {
	public:
		MadeTexture() = default;
		MadeTexture(MadeTexture&& other) noexcept : mHandle(std::exchange(other.mHandle, {})) {}
		MadeTexture& operator=(MadeTexture&& other) noexcept {
			if (this != &other) {
				release();
				mHandle = std::exchange(other.mHandle, {});
			}
			return *this;
		}
		~MadeTexture() { release(); }
		void make(const SFE::Render::TextureHandle handle) {
			release();
			mHandle = handle;
		}
		SFE::Render::TextureHandle take() { return std::exchange(mHandle, {}); }
		explicit operator bool() const { return static_cast<bool>(mHandle); }

	private:
		void release() {
			auto* engine = SFE::Engine::instance();
			if (mHandle && engine && engine->rhi()) {
				engine->rhi()->destroyTexture(mHandle);
			}
			mHandle = {};
		}
		SFE::Render::TextureHandle mHandle{};
	};

	// An image read from its file, with what the loaders learn from its pixels.
	struct DecodedImage {
		std::unique_ptr<unsigned char, StbFree> data; // RGBA8
		// A compressed one's instead of `data`: every level, the first one included, in `format`.
		std::vector<std::vector<unsigned char>> blocks;
		SFE::Render::TextureFormat format = SFE::Render::TextureFormat::RGBA8;
		SFE::Render::TextureSwizzle swizzle = SFE::Render::TextureSwizzle::None;
		int width = 0;
		int height = 0;
		bool hasAlpha = false;
		bool hasCutoutAlpha = false;
		float fgMean = 0.f;
		// A compressed one read from this level on (a model's texture streamed: TextureStreaming::firstMade): `blocks`
		// start at it, `width` and `height` stay the whole picture's.
		uint32_t first = 0;
		// The cache file its levels are in, for TextureStreaming to read more of them; empty for one not kept there.
		std::string cached;
		// Where the RHI makes textures on any thread, the texture itself, and no pixels any more.
		MadeTexture made;

		bool read() const { return data || !blocks.empty() || made; }
	};

	// What the device's memory counts the textures read from files as (RenderHardwareInterface::textureGroups);
	// TextureStreaming has each by its path.
	constexpr const char* kFileTextures = "Texture files";
	constexpr const char* kFileArrays = "Texture file arrays";
	constexpr const char* kFarCopies = "Far copies of texture files";

	// A texture loaded from a file, in the image's format, with a full mip chain. Without the levels a distant
	// character samples one texel of a full size texture per pixel: the armour sparkles, and TAA averages the sparkle
	// into grey. The levels from the image's first on, the ones it was read with; `whole`: the whole chain's. Counted
	// as `name`.
	SFE::Render::TextureDesc fileTextureDesc(const DecodedImage& image, const bool whole = false, const char* name = kFileTextures) {
		const uint32_t first = whole ? 0u : image.first;
		SFE::Render::TextureDesc desc;
		desc.debugName = name;
		desc.always = name == kFarCopies ? "what a texture shows while its own levels are read" : name == kFileArrays
			? "a texture array is read whole, and the ground is drawn by it" : "TextureStreaming holds the levels the screen asks for";
		desc.width = (std::max)(1u, static_cast<uint32_t>(image.width) >> first);
		desc.height = (std::max)(1u, static_cast<uint32_t>(image.height) >> first);
		desc.format = image.format;
		desc.swizzle = image.swizzle;
		desc.dimension = SFE::Render::TextureDimension::Tex2D;
		desc.mipLevels = SFE::Render::mipLevelsFor(desc.width, desc.height);
		return desc;
	}

	// Every level of the image, the first one included, as the device takes them. An RGBA8 image's chain is built into
	// `chain`, which has to outlive them.
	std::vector<const void*> levelsOf(const DecodedImage& image, std::vector<std::vector<unsigned char>>& chain) {
		std::vector<const void*> levels;
		if (!image.blocks.empty()) {
			for (const auto& level : image.blocks) {
				levels.push_back(level.data());
			}
			return levels;
		}
		chain = AssetsModule::TextureHandler::buildMipChain(image.data.get(), image.width, image.height);
		levels.push_back(image.data.get());
		for (const auto& level : chain) {
			levels.push_back(level.data());
		}
		return levels;
	}

	// Repeating, trilinear and anisotropic.
	SFE::Render::SamplerDesc fileSamplerDesc() {
		SFE::Render::SamplerDesc samplerDesc;
		samplerDesc.minFilter = SFE::Render::FilterMode::LinearMipmapLinear;
		samplerDesc.magFilter = SFE::Render::FilterMode::Linear;
		samplerDesc.addressU = SFE::Render::AddressMode::Repeat;
		samplerDesc.addressV = SFE::Render::AddressMode::Repeat;
		samplerDesc.addressW = SFE::Render::AddressMode::Repeat;
		// Without it a surface seen at a glancing angle picks the mip for the axis it is stretched along and
		// loses the detail on the other one, which looks like a smeared, low resolution texture. Both backends
		// clamp this to what the device allows. It is also the one piece of texture filtering the two implement
		// differently, so the frame comparison shows about 6% of pixels differing at the horizon rather than 1%.
		samplerDesc.maxAnisotropy = 16.f;
		return samplerDesc;
	}

	// The texture with its whole chain made right here, on whatever thread this is (the RHI makes from any thread), and
	// the pixels let go.
	void prepare(DecodedImage& image, const SFE::Render::TextureDesc& desc) {
		auto* rhi = SFE::Engine::instance()->rhi();
		if (image.made || !image.read()) {
			return;
		}
		std::vector<std::vector<unsigned char>> chain;
		image.made.make(rhi->createTextureLevels(desc, levelsOf(image, chain)));
		if (image.made) {
			image.data.reset();
			image.blocks = {};
		}
	}

	DecodedImage decodePixels(const std::string& file, const bool flip) {
		DecodedImage image;
		int channels = 0;
		// stb's flag for this thread only: loads run on several at once.
		stbi_set_flip_vertically_on_load_thread(flip);
		image.data.reset(stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(file.data()), static_cast<int>(file.size()),
			&image.width, &image.height, &channels, 4));
		if (!image.data) {
			return image;
		}
		const int n = image.width * image.height;
		double fgSum = 0.0;
		int fgCount = 0;
		int partialAlpha = 0;
		for (int i = 0; i < n; ++i) {
			const unsigned char* px = image.data.get() + i * 4;
			if (px[3] < 250) {
				image.hasAlpha = true;
			}
			if (px[3] > 8 && px[3] < 250) {
				++partialAlpha;
			}
			const float m = (std::max)(px[0], (std::max)(px[1], px[2])) / 255.f;
			if (m > 0.04f) {
				fgSum += m;
				++fgCount;
			}
		}
		image.hasCutoutAlpha = partialAlpha > static_cast<int>(n * 0.015);
		image.fgMean = fgCount > 0 ? static_cast<float>(fgSum / static_cast<double>(fgCount)) : 0.f;
		return image;
	}

	// One level's RGBA8 pixels in blocks: BC4 of the red (`grey`), else BC7.
	std::vector<unsigned char> encodeBlocks(const unsigned char* src, const int w, const int h, const bool grey) {
		static std::once_flag once;
		std::call_once(once, [] {
			bc7enc_compress_block_init();
			rgbcx::init();
		});
		bc7enc_compress_block_params params;
		bc7enc_compress_block_params_init(&params);
		// Normal maps and packed masks are data rather than colour: the error is counted in RGB, not in luma.
		bc7enc_compress_block_params_init_linear_weights(&params);
		const size_t blockBytes = grey ? 8u : 16u;
		const int blocksWide = (w + 3) / 4;
		std::vector<unsigned char> out(static_cast<size_t>(blocksWide) * ((h + 3) / 4) * blockBytes);
		std::vector<int> rows((h + 3) / 4);
		std::iota(rows.begin(), rows.end(), 0);
		SFE::Tasks::forEach(rows.begin(), rows.end(), [&](const int by) {
			unsigned char pixels[16 * 4];
			for (int bx = 0; bx < blocksWide; ++bx) {
				for (int y = 0; y < 4; ++y) {
					for (int x = 0; x < 4; ++x) {
						// Past the edge of a side that is not a multiple of 4: the last texel again.
						const int sx = (std::min)(bx * 4 + x, w - 1);
						const int sy = (std::min)(by * 4 + y, h - 1);
						std::memcpy(pixels + (y * 4 + x) * 4, src + (static_cast<size_t>(sy) * w + sx) * 4, 4);
					}
				}
				unsigned char* block = out.data() + (static_cast<size_t>(by) * blocksWide + bx) * blockBytes;
				if (grey) {
					rgbcx::encode_bc4_hq(block, pixels);
				}
				else {
					bc7enc_compress_block(block, pixels, &params);
				}
			}
		});
		return out;
	}

	// The image and its chain block compressed, in place of its pixels: BC4 of the red when it is grey and opaque, read
	// as grey (TextureSwizzle::Grey), BC7 otherwise -- or BC7 whatever it is, `asColour`, for a layer of an array that
	// has colour ones (loadTextureArray). Grey allows two levels between the channels, which a grey picture saved as
	// colour -- a JPEG above all -- has.
	void compress(DecodedImage& image, const bool asColour = false) {
		const size_t texels = static_cast<size_t>(image.width) * image.height;
		bool grey = !image.hasAlpha && !asColour;
		for (size_t i = 0; grey && i < texels; ++i) {
			const unsigned char* px = image.data.get() + i * 4;
			grey = std::abs(px[0] - px[1]) <= 2 && std::abs(px[0] - px[2]) <= 2;
		}
		image.format = grey ? SFE::Render::TextureFormat::BC4_UNORM : SFE::Render::TextureFormat::BC7_UNORM;
		image.swizzle = grey ? SFE::Render::TextureSwizzle::Grey : SFE::Render::TextureSwizzle::None;
		std::vector<std::vector<unsigned char>> chain;
		const auto levels = levelsOf(image, chain);
		std::vector<std::vector<unsigned char>> blocks;
		blocks.reserve(levels.size());
		for (size_t level = 0; level < levels.size(); ++level) {
			blocks.push_back(encodeBlocks(static_cast<const unsigned char*>(levels[level]), (std::max)(1, image.width >> level),
				(std::max)(1, image.height >> level), grey));
		}
		image.blocks = std::move(blocks);
		image.data.reset();
	}

	// What the cache holds ahead of a compressed image's levels. Bump kCompressedVersion when it, the encoders or their
	// settings change.
	constexpr int kCompressedVersion = 1;
	struct CompressedHeader {
		uint32_t width;
		uint32_t height;
		uint8_t format;
		uint8_t swizzle;
		uint8_t hasAlpha;
		uint8_t hasCutoutAlpha;
		float fgMean;
	};

	// Which of a cached picture's levels to read: all of them, from a given one on, or from where a model's texture
	// starts (TextureStreaming::firstMade, by its size, which the cache's header gives).
	struct FromLevel {
		uint32_t first = 0;
		bool tail = false;
	};

	// A compressed image as the cache keeps one, its levels from `from` on, those before passed over unread: false when
	// there are none whole there.
	bool readCached(const std::string& cached, DecodedImage& image, const FromLevel from = {}) {
		SFE::BinaryCache::Reader reader(cached);
		if (!reader) {
			return false;
		}
		CompressedHeader header{};
		reader.value(header);
		image.format = static_cast<SFE::Render::TextureFormat>(header.format);
		const uint32_t levels = SFE::Render::mipLevelsFor(header.width, header.height);
		image.first = (std::min)(from.tail ? TextureStreaming::firstMade(header.width, header.height) : from.first, levels - 1);
		image.blocks.resize(levels - image.first);
		bool whole = reader && SFE::Render::isBlockCompressed(image.format);
		for (uint32_t level = 0; whole && level < levels; ++level) {
			const uint64_t bytes = SFE::Render::imageBytes(image.format, (std::max)(1u, header.width >> level), (std::max)(1u, header.height >> level));
			if (level < image.first) {
				whole = reader.skipVector(1) == bytes && reader;
				continue;
			}
			auto& blocks = image.blocks[level - image.first];
			reader.vector(blocks);
			whole = reader && blocks.size() == bytes;
		}
		if (!whole) {
			image.blocks.clear();
			image.first = 0;
			return false;
		}
		image.width = static_cast<int>(header.width);
		image.height = static_cast<int>(header.height);
		image.swizzle = static_cast<SFE::Render::TextureSwizzle>(header.swizzle);
		image.hasAlpha = header.hasAlpha != 0;
		image.hasCutoutAlpha = header.hasCutoutAlpha != 0;
		image.fgMean = header.fgMean;
		return true;
	}

	// Whether it is there now. Every level of the image, which has them all.
	bool writeCached(const std::string& cached, const DecodedImage& image) {
		SFE::BinaryCache::Writer writer(cached);
		writer.value(CompressedHeader{ static_cast<uint32_t>(image.width), static_cast<uint32_t>(image.height),
			static_cast<uint8_t>(image.format), static_cast<uint8_t>(image.swizzle), image.hasAlpha, image.hasCutoutAlpha, image.fgMean });
		for (const auto& level : image.blocks) {
			writer.vector(level);
		}
		return writer.commit();
	}

	// Only the levels a streamed texture is made with (TextureStreaming::firstMade, by its size) kept of a whole chain:
	// the rest are read from its cache as they are asked for.
	void keepTail(DecodedImage& image) {
		const uint32_t first = (std::min)(TextureStreaming::firstMade(static_cast<uint32_t>(image.width), static_cast<uint32_t>(image.height)),
			static_cast<uint32_t>(image.blocks.size() - 1));
		image.blocks.erase(image.blocks.begin(), image.blocks.begin() + first);
		image.first = first;
	}

	// Whether a picture this size can be block compressed on every backend: Direct3D takes a block-compressed texture only
	// when its top level is whole 4x4 blocks (its smaller levels may be less).
	bool wholeBlocks(const int width, const int height) {
		return width % 4 == 0 && height % 4 == 0;
	}

	// A picture whose sides are not whole blocks drawn down to the nearest that are, up to three texels narrower, each texel
	// blended of the four round where it falls: left as it was, it stood on the device uncompressed and whole, four times its
	// size and never streamed. A small one stays as it is: it would be seen to change, and costs nothing.
	void fitToBlocks(DecodedImage& image) {
		constexpr int kLeast = 64;
		if (!image.data || wholeBlocks(image.width, image.height) || image.width < kLeast || image.height < kLeast) {
			return;
		}
		const int width = image.width / 4 * 4;
		const int height = image.height / 4 * 4;
		const size_t bytes = static_cast<size_t>(width) * height * 4;
		const unsigned char* from = image.data.get();
		auto* to = static_cast<unsigned char*>(std::malloc(bytes)); // freed as stb's own
		for (int y = 0; y < height; ++y) {
			const float v = (static_cast<float>(y) + 0.5f) * static_cast<float>(image.height) / static_cast<float>(height) - 0.5f;
			const int y0 = (std::max)(static_cast<int>(v), 0);
			const int y1 = (std::min)(y0 + 1, image.height - 1);
			const float fy = (std::max)(v - static_cast<float>(y0), 0.f);
			for (int x = 0; x < width; ++x) {
				const float u = (static_cast<float>(x) + 0.5f) * static_cast<float>(image.width) / static_cast<float>(width) - 0.5f;
				const int x0 = (std::max)(static_cast<int>(u), 0);
				const int x1 = (std::min)(x0 + 1, image.width - 1);
				const float fx = (std::max)(u - static_cast<float>(x0), 0.f);
				for (int c = 0; c < 4; ++c) {
					const auto at = [&](const int px, const int py) { return static_cast<float>(from[(static_cast<size_t>(py) * image.width + px) * 4 + c]); };
					const float top = at(x0, y0) + (at(x1, y0) - at(x0, y0)) * fx;
					const float bottom = at(x0, y1) + (at(x1, y1) - at(x0, y1)) * fx;
					to[(static_cast<size_t>(y) * width + x) * 4 + c] = static_cast<unsigned char>(top + (bottom - top) * fy + 0.5f);
				}
			}
		}
		image.data.reset(to);
		image.width = width;
		image.height = height;
	}

	// An image file's bytes compressed (compress, `asColour` as there): from the cache, which knows the file by its
	// contents, or encoded and kept there, its sides whole blocks (fitToBlocks); a small one whose sides are not stays as
	// its pixels.
	// `tail`: only the levels a model's texture starts with (TextureStreaming::firstMade), the rest left in the cache to
	// be read as they are asked for.
	DecodedImage readCompressed(const std::string& file, const bool flip, const bool tail, const bool asColour = false) {
		const uint64_t key = SFE::BinaryCache::hash(file, SFE::BinaryCache::hash(
			std::format("texture v{} flip {}{}", kCompressedVersion, flip, asColour ? " colour" : "")));
		const auto cached = SFE::BinaryCache::path("texture", key);
		if (DecodedImage image; readCached(cached, image, { 0, tail }) && wholeBlocks(image.width, image.height)) {
			image.cached = cached;
			return image;
		}
		auto image = decodePixels(file, flip);
		fitToBlocks(image);
		if (!image.data || !wholeBlocks(image.width, image.height)) {
			return image;
		}
		compress(image, asColour);
		if (writeCached(cached, image)) {
			image.cached = cached;
			if (tail) {
				keepTail(image);
			}
		}
		return image;
	}

	// `tail`: a Streamed one's tail alone (keepTail), where the cache has its levels; a Compressed one is read whole.
	DecodedImage decodeImage(const std::string& path, const bool flip, const TextureStorage storage = TextureStorage::Raw, const bool tail = false) {
		const auto file = SFE::FileSystem::readBytes(path);
		if (file.empty()) {
			return {};
		}
		return storage == TextureStorage::Raw ? decodePixels(file, flip) : readCompressed(file, flip, tail && storage == TextureStorage::Streamed);
	}

	// Compressed images predecode read ahead, unflipped, waiting for loadTexture to take them.
	std::mutex gPredecodedMutex;
	std::unordered_map<std::string, DecodedImage> gPredecoded;

	// A texture is cached by its path alone, so a later request gets what the first one asked for. Asked for with another
	// flip or storage, the request is not what it gets: said loudly, once a path. A hold re-takes and asks nothing: it
	// passes the cached texture's own (ModelLoader's hold).
	std::mutex gMismatchMutex;
	std::unordered_set<std::string> gMismatched;

	void sayMismatch(const std::string& path, const Texture& cached, bool flip, TextureStorage storage) {
		if (cached.flip == flip && cached.storage == storage) {
			return;
		}
		{
			std::lock_guard lock(gMismatchMutex);
			if (!gMismatched.insert(path).second) {
				return;
			}
		}
		const auto name = [](TextureStorage s) { return s == TextureStorage::Streamed ? "Streamed" : s == TextureStorage::Compressed ? "Compressed" : "Raw"; };
		SFE::LogsModule::Logger::LOG_ERROR("TextureHandler::loadTexture %s asked for with flip %d, %s, but it is cached with flip %d, %s (the first request's), which it gets",
			path.c_str(), flip ? 1 : 0, name(storage), cached.flip ? 1 : 0, name(cached.storage));
	}

	// Runs fn(i) for i in [0, count) on the workers, one picture a piece: they are read and decoded, of any size.
	void forEachOnWorkers(const size_t count, const std::function<void(size_t)>& fn) {
		SFE::Tasks::forEach(count, fn, 1, "Texture load");
	}

	// A decoded image made `texture`'s on the device: taken where it was made already (prepare), made here otherwise, on
	// whatever thread this is, with the whole chain, ours rather than the driver's (createTextureLevels; createTexture
	// with data would build the levels itself, the part the backends disagree on).
	// What the device holds of it is told to TextureStreaming as `kind`.
	void putOnDevice(Texture& texture, const SFE::Render::TextureDesc& desc, DecodedImage&& image, const TextureStreaming::Kind kind) {
		auto* rhi = SFE::Engine::instance()->rhi();
		std::vector<std::vector<unsigned char>> chain;
		texture.texture = image.made ? image.made.take() : rhi->createTextureLevels(desc, levelsOf(image, chain));
		if (!texture.sampler) {
			texture.sampler = rhi->createSampler(fileSamplerDesc());
		}
		if (texture.texture) {
			TextureStreaming::made(texture, image.first ? fileTextureDesc(image, true, desc.debugName) : desc, kind, image.first, image.cached);
		}
	}

	// A texture read from one file as TextureStreaming knows it: a model's material texture where it is streamed
	// (TextureStorage::Streamed, and block compressed: a picture whose sides are not whole blocks is not), a whole picture
	// otherwise.
	TextureStreaming::Kind kindOf(const TextureStorage storage, const SFE::Render::TextureFormat format) {
		return storage == TextureStorage::Streamed && SFE::Render::isBlockCompressed(format) ? TextureStreaming::Kind::Model
			: TextureStreaming::Kind::Whole;
	}

	// What each texture made here is made of, to make it again on another device (Render::DeviceLife): one image file
	// (loadTexture, the texture's own path, flip and storage), a texture array's files, or the far copy of a file.
	struct Source {
		enum class From : uint8_t { File, Array, Distant, Maker } from = From::File;
		std::vector<std::string> paths; // an array's layers; a far copy's file
		int most = 0;                    // a far copy's widest side
		std::function<void(Texture&)> make; // a maker's (madeBy)
	};
	// Never let go of: a texture kept to the process's end goes after this file's statics may have.
	std::mutex& gSourcesMutex = *new std::mutex;
	std::unordered_map<Texture*, Source>& gSources = *new std::unordered_map<Texture*, Source>;
	void letGoOfTextures();
	void makeTextures();
	void remember(Texture& texture, Source source) {
		static SFE::Render::DeviceLife::Membership life("textures", SFE::Render::DeviceLife::Layer::Assets, letGoOfTextures, makeTextures);
		std::lock_guard lock(gSourcesMutex);
		gSources[&texture] = std::move(source);
	}

	// Textures releaseTexture let go of, each with whether a thread is reading it back now.
	std::mutex gReleasedMutex;
	std::condition_variable gReadBack;
	std::unordered_map<Texture*, bool> gReleased;

	// A texture let go of read from its file and put on the device again, as it was read the first time, by the first
	// thread to ask for it; another asking meanwhile waits for that, an engine thread (the main one, the device's) doing
	// what is queued for it as it waits (as ModelLoader::load does).
	void readBack(Texture& texture) {
		std::unique_lock lock(gReleasedMutex);
		auto it = gReleased.find(&texture);
		if (it == gReleased.end()) {
			return;
		}
		if (it->second) {
			const bool pumps = SFE::Tasks::is(SFE::Tasks::Thread::Main) || SFE::Tasks::is(SFE::Tasks::Thread::Render);
			while (gReleased.contains(&texture)) {
				if (!pumps) {
					gReadBack.wait(lock);
					continue;
				}
				gReadBack.wait_for(lock, std::chrono::milliseconds(1));
				lock.unlock();
				SFE::Tasks::pump();
				lock.lock();
			}
			return;
		}
		it->second = true;
		lock.unlock();
		auto image = decodeImage(texture.assetPath, texture.flip, texture.storage, true);
		if (image.read()) {
			const auto desc = fileTextureDesc(image);
			prepare(image, desc);
			putOnDevice(texture, desc, std::move(image), kindOf(texture.storage, desc.format));
		}
		lock.lock();
		gReleased.erase(&texture);
		gReadBack.notify_all();
	}
}

Texture::~Texture() {
	std::lock_guard lock(gSourcesMutex);
	gSources.erase(this);
}

TextureHandler::Predecoded::~Predecoded() {
	std::lock_guard lock(gPredecodedMutex);
	for (const auto& path : mPaths) {
		gPredecoded.erase(path);
	}
}

TextureHandler::Predecoded TextureHandler::predecode(const std::vector<std::string>& paths) {
	Predecoded ahead;
	{
		std::lock_guard lock(gPredecodedMutex);
		for (const auto& path : paths) {
			if (!AssetsManager::instance()->getAsset<Texture>(path) && !gPredecoded.contains(path)
				&& std::find(ahead.mPaths.begin(), ahead.mPaths.end(), path) == ahead.mPaths.end()) {
				ahead.mPaths.push_back(path);
			}
		}
	}
	forEachOnWorkers(ahead.mPaths.size(), [&](const size_t i) {
		auto image = decodeImage(ahead.mPaths[i], false, TextureStorage::Streamed, true);
		if (!image.read()) {
			return;
		}
		prepare(image, fileTextureDesc(image));
		std::lock_guard lock(gPredecodedMutex);
		gPredecoded.emplace(ahead.mPaths[i], std::move(image));
	});
	return ahead;
}

namespace {
	// A texture array's layers read, in parallel, as its picture is made of them; none when one is missing or not the
	// size or format of the first.
	std::vector<DecodedImage> decodeArray(const std::string& name, const std::vector<std::string>& paths) {
		std::vector<DecodedImage> images(paths.size());
		forEachOnWorkers(paths.size(), [&](const size_t i) {
			images[i] = decodeImage(paths[i], false, TextureStorage::Compressed);
		});
		// Its layers are sampled alike, so they are compressed alike: a grey one (BC4, which only a texture of its own
		// reads as grey) among colour ones is compressed again as colour. An array of grey ones stays grey.
		const auto isGrey = [](const DecodedImage& image) { return image.format == SFE::Render::TextureFormat::BC4_UNORM; };
		if (std::any_of(images.begin(), images.end(), [&](const DecodedImage& image) { return image.read() && !isGrey(image); })) {
			forEachOnWorkers(paths.size(), [&](const size_t i) {
				if (images[i].read() && isGrey(images[i])) {
					const auto file = SFE::FileSystem::readBytes(paths[i]);
					images[i] = file.empty() ? DecodedImage{} : readCompressed(file, false, false, true);
				}
			});
		}
		for (size_t i = 0; i < images.size(); ++i) {
			if (!images[i].read() || images[i].width != images.front().width || images[i].height != images.front().height
				|| images[i].format != images.front().format) {
				SFE::LogsModule::Logger::LOG_ERROR("TextureHandler::texture array %s: %s is missing or not the size or format of the first layer",
					name.c_str(), paths[i].c_str());
				return {};
			}
		}
		return images;
	}

	// A texture array's layers, read alike, on the device: its whole chain each. `desc` what it was made by.
	SFE::Render::TextureHandle makeArrayOnDevice(const std::vector<DecodedImage>& images, SFE::Render::TextureDesc& desc) {
		desc = fileTextureDesc(images.front(), false, kFileArrays);
		desc.dimension = SFE::Render::TextureDimension::Array;
		desc.depth = static_cast<uint32_t>(images.size());
		desc.arrayLayers = desc.depth;
		auto* rhi = SFE::Engine::instance()->rhi();
		const auto texture = rhi->createTexture(desc, nullptr);
		for (uint32_t layer = 0; layer < desc.depth; ++layer) {
			std::vector<std::vector<unsigned char>> chain;
			const auto levels = levelsOf(images[layer], chain);
			for (uint32_t level = 0; level < desc.mipLevels && level < levels.size(); ++level) {
				rhi->updateTexture(texture, 0, 0, (std::max)(1u, desc.width >> level), (std::max)(1u, desc.height >> level), desc.format,
					levels[level], level, layer);
			}
		}
		return texture;
	}

	// Those layers made `texture`'s, told to TextureStreaming.
	void putArrayOnDevice(Texture& texture, const std::vector<DecodedImage>& images) {
		SFE::Render::TextureDesc desc;
		texture.texture = makeArrayOnDevice(images, desc);
		texture.format = desc.format;
		texture.sampler = SFE::Engine::instance()->rhi()->createSampler(fileSamplerDesc());
		if (texture.texture) {
			TextureStreaming::made(texture, desc, TextureStreaming::Kind::Array);
		}
	}
}

void TextureHandler::madeBy(Texture& texture, std::function<void(Texture&)> make) {
	make(texture);
	remember(texture, { .from = Source::From::Maker, .make = std::move(make) });
}

Texture* TextureHandler::loadTextureArray(const std::string& name, const std::vector<std::string>& paths) {
	if (auto* texture = AssetsManager::instance()->getAsset<Texture>(name)) {
		return texture;
	}
	auto images = decodeArray(name, paths);
	if (images.empty()) {
		return &TextureHandler::instance()->mDefaultTex;
	}

	auto* texture = AssetsManager::instance()->createAsset<Texture>(name);
	putArrayOnDevice(*texture, images);
	remember(*texture, { Source::From::Array, paths });
	return texture;
}

TextureHandler::ArrayMade& TextureHandler::ArrayMade::operator=(ArrayMade&& other) noexcept {
	std::swap(mPaths, other.mPaths);
	std::swap(mDesc, other.mDesc);
	std::swap(mTexture, other.mTexture);
	return *this;
}

TextureHandler::ArrayMade::~ArrayMade() {
	if (mTexture) {
		SFE::Engine::instance()->rhi()->destroyTexture(mTexture);
	}
}

TextureHandler::ArrayMade TextureHandler::makeTextureArray(const std::string& name, const std::vector<std::string>& paths) {
	ArrayMade made;
	if (const auto images = decodeArray(name, paths); !images.empty()) {
		made.mPaths = paths;
		made.mTexture = makeArrayOnDevice(images, made.mDesc);
	}
	return made;
}

void TextureHandler::changeTextureArray(Texture& array, ArrayMade made) {
	if (!array.texture || !made.mTexture) {
		return;
	}
	// Traded: what the array held goes with `made`.
	SFE::Engine::instance()->rhi()->exchangeTextures(array.texture, made.mTexture);
	array.format = made.mDesc.format;
	TextureStreaming::made(array, made.mDesc, TextureStreaming::Kind::Array);
	remember(array, { Source::From::Array, made.mPaths });
}

std::vector<unsigned char> TextureHandler::readPixels(const std::string& path, int& width, int& height) {
	const auto image = decodeImage(path, false);
	if (!image.data) {
		width = height = 0;
		return {};
	}
	width = image.width;
	height = image.height;
	return { image.data.get(), image.data.get() + static_cast<size_t>(width) * height * 4 };
}

std::vector<std::vector<unsigned char>> TextureHandler::compressedLevels(const uint64_t key, const uint32_t side,
	const std::function<std::vector<std::vector<unsigned char>>()>& make) {
	const auto cached = SFE::BinaryCache::path("texture", SFE::BinaryCache::hash(std::format("levels v{} {} {}", kCompressedVersion, side, key)));
	const uint32_t count = SFE::Render::mipLevelsFor(side, side);
	std::vector<std::vector<unsigned char>> levels(count);
	const auto sideOf = [&](const uint32_t level) { return (std::max)(1u, side >> level); };
	{
		SFE::BinaryCache::Reader reader(cached);
		bool whole = static_cast<bool>(reader);
		for (uint32_t level = 0; whole && level < count; ++level) {
			reader.vector(levels[level]);
			whole = reader && levels[level].size() == SFE::Render::imageBytes(SFE::Render::TextureFormat::BC7_UNORM, sideOf(level), sideOf(level));
		}
		if (whole) {
			return levels;
		}
	}
	const auto pixels = make();
	if (pixels.size() < count) {
		return {};
	}
	SFE::BinaryCache::Writer writer(cached);
	for (uint32_t level = 0; level < count; ++level) {
		levels[level] = encodeBlocks(pixels[level].data(), static_cast<int>(sideOf(level)), static_cast<int>(sideOf(level)), false);
		writer.vector(levels[level]);
	}
	writer.commit();
	return levels;
}

size_t TextureHandler::reloadChanged(std::string& unchanged) {
	auto* rhi = SFE::Engine::instance()->rhi();
	size_t made = 0;
	// Written where the device is (Render::DeviceThread), each picture as it is read.
	bool waited = false;
	for (auto* texture : AssetsManager::instance()->changedOnDisk<Texture>()) {
		// Only one read from a single image file (loadTexture) is read again.
		if (!texture->texture || !texture->width) {
			continue;
		}
		AssetsManager::stamp(*texture);
		auto image = decodeImage(texture->assetPath, texture->flip, texture->storage);
		if (!image.read()) {
			continue;
		}
		if (image.width != texture->width || image.height != texture->height || image.format != texture->format) {
			unchanged += (unchanged.empty() ? "" : ", ") + texture->assetPath;
			continue;
		}
		texture->hasAlpha = image.hasAlpha;
		texture->hasCutoutAlpha = image.hasCutoutAlpha;
		texture->fgMean = image.fgMean;
		// A streamed one has only some of its levels: those it holds are read again from the new cache.
		if (TextureStreaming::reread(*texture, image.cached)) {
			++made;
			continue;
		}
		std::vector<std::vector<unsigned char>> chain;
		const auto levels = levelsOf(image, chain);
		SFE::Render::DeviceThread::run([&] {
			if (!waited) {
				rhi->waitIdle();
				waited = true;
			}
			for (uint32_t level = 0; level < levels.size(); ++level) {
				rhi->updateTexture(texture->texture, 0, 0, (std::max)(1, image.width >> level), (std::max)(1, image.height >> level),
					texture->format, levels[level], level);
			}
		}, "Texture reload");
		texture->hasAlpha = image.hasAlpha;
		texture->hasCutoutAlpha = image.hasCutoutAlpha;
		texture->fgMean = image.fgMean;
		++made;
	}
	return made;
}

std::vector<std::vector<unsigned char>> TextureHandler::buildMipChain(const unsigned char* rgba, int width, int height) {
	std::vector<std::vector<unsigned char>> levels;
	if (!rgba || width <= 0 || height <= 0) {
		return levels;
	}
	// A cut-out's coverage: the share of texels at or over the alpha test's 0.5. Averaging thins it level by level --
	// a pine needle a few texels wide is under the threshold after two -- until a tree far away is bare twigs. So
	// each level's alpha is scaled up until it covers as much as the image does, as the alpha test will see it.
	const auto histogram = [](const unsigned char* pixels, const size_t bytes) {
		std::array<size_t, 256> counts{};
		for (size_t i = 3; i < bytes; i += 4) {
			++counts[pixels[i]];
		}
		return counts;
	};
	const auto keepCoverage = [&](std::vector<unsigned char>& pixels, float target) {
		const auto counts = histogram(pixels.data(), pixels.size());
		const size_t want = static_cast<size_t>(target * static_cast<float>(pixels.size() / 4));
		// The lowest alpha that, lifted to 0.5, covers no more than wanted.
		size_t covered = 0;
		int threshold = 128;
		for (int a = 255; a > 0; --a) {
			if (covered + counts[a] > want) {
				break;
			}
			covered += counts[a];
			threshold = a;
		}
		if (threshold >= 128) {
			return;
		}
		const float scale = 128.f / static_cast<float>(threshold);
		for (size_t i = 3; i < pixels.size(); i += 4) {
			pixels[i] = static_cast<unsigned char>((std::min)(255.f, static_cast<float>(pixels[i]) * scale + 0.5f));
		}
	};
	float coverage = 0.f;
	{
		const auto counts = histogram(rgba, static_cast<size_t>(width) * height * 4);
		size_t over = 0;
		for (int a = 128; a < 256; ++a) {
			over += counts[a];
		}
		const size_t texels = static_cast<size_t>(width) * height;
		// Only an image with a real cut-out: at least 1% of it out, and something in.
		if (texels - over > texels / 100 && over > 0) {
			coverage = static_cast<float>(over) / static_cast<float>(texels);
		}
	}
	const unsigned char* src = rgba;
	int sw = width;
	int sh = height;
	while (sw > 1 || sh > 1) {
		const int dw = (std::max)(1, sw / 2);
		const int dh = (std::max)(1, sh / 2);
		std::vector<unsigned char> level(static_cast<size_t>(dw) * dh * 4);
		for (int y = 0; y < dh; ++y) {
			// An odd source side leaves a row or column over; the last destination texel takes it, which is
			// what both drivers' box filters do and keeps the edge from being dropped.
			const int y0 = (std::min)(y * 2, sh - 1);
			const int y1 = (std::min)(y0 + 1, sh - 1);
			for (int x = 0; x < dw; ++x) {
				const int x0 = (std::min)(x * 2, sw - 1);
				const int x1 = (std::min)(x0 + 1, sw - 1);
				const unsigned char* a = src + (static_cast<size_t>(y0) * sw + x0) * 4;
				const unsigned char* b = src + (static_cast<size_t>(y0) * sw + x1) * 4;
				const unsigned char* c = src + (static_cast<size_t>(y1) * sw + x0) * 4;
				const unsigned char* d = src + (static_cast<size_t>(y1) * sw + x1) * 4;
				unsigned char* out = level.data() + (static_cast<size_t>(y) * dw + x) * 4;
				for (int ch = 0; ch < 4; ++ch) {
					// +2 rounds to nearest, so a flat area keeps its exact value down the whole chain.
					out[ch] = static_cast<unsigned char>((a[ch] + b[ch] + c[ch] + d[ch] + 2) / 4);
				}
			}
		}
		if (coverage > 0.f) {
			keepCoverage(level, coverage);
		}
		levels.push_back(std::move(level));
		src = levels.back().data();
		sw = dw;
		sh = dh;
	}
	return levels;
}

Texture* TextureHandler::loadTexture(const std::string& path, bool flip, TextureStorage storage) {
	if (auto* texture = AssetsManager::instance()->getAsset<Texture>(path)) {
		sayMismatch(path, *texture, flip, storage);
		readBack(*texture);
		return texture;
	}

	DecodedImage image;
	if (!flip && storage == TextureStorage::Streamed) {
		std::lock_guard lock(gPredecodedMutex);
		if (const auto it = gPredecoded.find(path); it != gPredecoded.end()) {
			image = std::move(it->second);
			gPredecoded.erase(it);
		}
	}
	if (!image.read()) {
		image = decodeImage(path, flip, storage, true);
	}
	if (!image.read()) {
		SFE::LogsModule::Logger::LOG_ERROR("TextureHandler::can't load texture %s", path.c_str());
		return &TextureHandler::instance()->mDefaultTex;
	}
	const auto desc = fileTextureDesc(image);
	prepare(image, desc);

	auto* texture = AssetsManager::instance()->createAsset<Texture>(path);
	texture->hasAlpha = image.hasAlpha;
	texture->hasCutoutAlpha = image.hasCutoutAlpha;
	texture->fgMean = image.fgMean;
	texture->width = image.width;
	texture->height = image.height;
	texture->flip = flip;
	texture->storage = storage;
	texture->format = image.format;
	putOnDevice(*texture, desc, std::move(image), kindOf(storage, desc.format));
	remember(*texture, {});
	return texture;
}

void AssetsModule::releaseTexture(Texture& texture) {
	// Only one read from a single image file: loadTexture reads it again.
	if (!texture.texture || !texture.width) {
		return;
	}
	std::lock_guard lock(gReleasedMutex);
	if (gReleased.contains(&texture)) {
		return;
	}
	SFE::Engine::instance()->rhi()->destroyTexture(texture.texture);
	texture.texture = {};
	TextureStreaming::released(texture);
	gReleased.emplace(&texture, false);
}

namespace {
	std::string distantName(const std::string& path, const int most) {
		return std::format("{}@{}", path, most);
	}

	// A picture whose sides are not whole blocks (wholeBlocks) is not compressed, the model's own texture keeping its
	// pixels (readCompressed): its far copy keeps them as well, from the first level of their chain no wider or higher
	// than `most`. Not cached: such a picture is a rare one, and small.
	void keepPixelsUpTo(DecodedImage& image, const int most) {
		if ((std::max)(image.width, image.height) <= most) {
			return;
		}
		const auto chain = AssetsModule::TextureHandler::buildMipChain(image.data.get(), image.width, image.height);
		int width = image.width;
		int height = image.height;
		for (const auto& level : chain) {
			width = (std::max)(1, width / 2);
			height = (std::max)(1, height / 2);
			if ((std::max)(width, height) <= most) {
				// Freed as stb frees what it decodes (StbFree), so with its allocator's other half.
				auto* pixels = static_cast<unsigned char*>(std::malloc(level.size()));
				if (!pixels) {
					return;
				}
				std::memcpy(pixels, level.data(), level.size());
				image.data.reset(pixels);
				image.width = width;
				image.height = height;
				return;
			}
		}
	}

	// The copy's image, made on the device where the RHI does that off it: any thread. None where the file does not
	// read.
	DecodedImage distantImage(const std::string& path, const int most) {
		// Kept in the cache by the file's size and time, as ModelCache knows a model's files, rather than by its contents:
		// knowing those would read the whole image, the very thing a copy of its small levels saves.
		const auto file = SFE::FileSystem::resolve(path);
		std::error_code error;
		const auto stamp = std::format("distant texture v{} {} {} {} {}", kCompressedVersion, file.string(), std::filesystem::file_size(file, error),
			std::filesystem::last_write_time(file, error).time_since_epoch().count(), most);
		const auto cached = SFE::BinaryCache::path("texture", SFE::BinaryCache::hash(stamp));
		DecodedImage image;
		// Its tail, the rest read from the cache as it is asked for (TextureStreaming, Kind::Distant).
		if (readCached(cached, image, { 0, true })) {
			image.cached = cached;
		}
		else {
			image = decodeImage(path, false, TextureStorage::Compressed);
			if (image.blocks.empty()) {
				if (image.data) {
					keepPixelsUpTo(image, most);
					prepare(image, fileTextureDesc(image, false, kFarCopies));
				}
				return image;
			}
			// The levels wider or higher than `most` left out: the next one down is the first.
			size_t skip = 0;
			while (skip + 1 < image.blocks.size() && (std::max)(image.width >> skip, image.height >> skip) > most) {
				++skip;
			}
			image.blocks.erase(image.blocks.begin(), image.blocks.begin() + static_cast<std::ptrdiff_t>(skip));
			image.width = (std::max)(1, image.width >> skip);
			image.height = (std::max)(1, image.height >> skip);
			if (writeCached(cached, image) && wholeBlocks(image.width, image.height)) {
				image.cached = cached;
				keepTail(image);
			}
		}
		prepare(image, fileTextureDesc(image, false, kFarCopies));
		return image;
	}

	// Distant copies read ahead (distantTextures), by their names, for distantTexture to take.
	std::mutex gDistantAheadMutex;
	std::unordered_map<std::string, DecodedImage> gDistantAhead;
}

void AssetsModule::distantTextures(const std::vector<std::string>& paths, const int most) {
	std::vector<std::string> wanted;
	{
		std::lock_guard lock(gDistantAheadMutex);
		for (const auto& path : paths) {
			const auto name = distantName(path, most);
			if (!AssetsManager::instance()->getAsset<Texture>(name) && !gDistantAhead.contains(name)
				&& std::find(wanted.begin(), wanted.end(), path) == wanted.end()) {
				wanted.push_back(path);
			}
		}
	}
	std::vector<DecodedImage> images(wanted.size());
	forEachOnWorkers(wanted.size(), [&](const size_t i) { images[i] = distantImage(wanted[i], most); });
	{
		std::lock_guard lock(gDistantAheadMutex);
		for (size_t i = 0; i < wanted.size(); ++i) {
			if (images[i].read()) {
				gDistantAhead.emplace(distantName(wanted[i], most), std::move(images[i]));
			}
		}
	}
	// Each made where the device is, from what was read: what puts it there no longer reads or prepares it.
	for (const auto& path : wanted) {
		distantTexture(path, most);
	}
}

Texture* AssetsModule::distantTexture(const std::string& path, const int most) {
	const auto name = distantName(path, most);
	if (auto* texture = AssetsManager::instance()->getAsset<Texture>(name)) {
		return texture;
	}
	DecodedImage image;
	{
		std::lock_guard lock(gDistantAheadMutex);
		if (const auto ahead = gDistantAhead.find(name); ahead != gDistantAhead.end()) {
			image = std::move(ahead->second);
			gDistantAhead.erase(ahead);
		}
	}
	if (!image.read()) {
		image = distantImage(path, most);
	}
	if (!image.read()) {
		SFE::LogsModule::Logger::LOG_ERROR("distantTexture: can't load texture %s", path.c_str());
		return &TextureHandler::instance()->mDefaultTex;
	}
	const auto desc = fileTextureDesc(image, false, kFarCopies);
	auto* texture = AssetsManager::instance()->createAsset<Texture>(name);
	texture->hasAlpha = image.hasAlpha;
	texture->hasCutoutAlpha = image.hasCutoutAlpha;
	texture->fgMean = image.fgMean;
	texture->format = image.format;
	// No width: not one read from a file as it is, so neither releaseTexture nor reloadChanged takes it.
	putOnDevice(*texture, desc, std::move(image), TextureStreaming::Kind::Distant);
	remember(*texture, { Source::From::Distant, { path }, most });
	return texture;
}

namespace {
	void letGoOfTextures() {
		TextureStreaming::letGoOfDevice();
		auto* rhi = SFE::Engine::instance()->rhi();
		{
			std::lock_guard lock(gSourcesMutex);
			for (const auto& [texture, source] : gSources) {
				if (texture->texture) {
					rhi->destroyTexture(texture->texture);
				}
				if (texture->sampler) {
					rhi->destroySampler(texture->sampler);
				}
				texture->texture = {};
				texture->sampler = {};
			}
		}
		// What was read ahead and made on the device already goes with it: read again when it is asked for.
		{
			std::lock_guard lock(gPredecodedMutex);
			std::erase_if(gPredecoded, [](const auto& ahead) { return static_cast<bool>(ahead.second.made); });
		}
		std::lock_guard lock(gDistantAheadMutex);
		std::erase_if(gDistantAhead, [](const auto& ahead) { return static_cast<bool>(ahead.second.made); });
	}

	void makeTextures() {
		std::vector<std::pair<Texture*, Source>> all;
		{
			std::lock_guard lock(gSourcesMutex);
			all.assign(gSources.begin(), gSources.end());
		}
		// One let go of by releaseTexture stays so: read back as it is next asked for.
		{
			std::lock_guard lock(gReleasedMutex);
			std::erase_if(all, [](const auto& one) { return gReleased.contains(one.first); });
		}
		// A maker's made on this thread, after the files they may read.
		std::vector<std::pair<Texture*, Source>> made;
		std::copy_if(all.begin(), all.end(), std::back_inserter(made), [](const auto& one) { return one.second.from == Source::From::Maker; });
		std::erase_if(all, [](const auto& one) { return one.second.from == Source::From::Maker; });
		// Read: a file each on the workers, an array's layers as it was read first (decodeArray); put on the device here.
		std::vector<std::vector<DecodedImage>> images(all.size());
		for (size_t i = 0; i < all.size(); ++i) {
			if (all[i].second.from == Source::From::Array) {
				images[i] = decodeArray(all[i].first->assetPath, all[i].second.paths);
			}
		}
		forEachOnWorkers(all.size(), [&](const size_t i) {
			const auto& [texture, source] = all[i];
			switch (source.from) {
			case Source::From::Maker:
				break;
			case Source::From::File:
				images[i].push_back(decodeImage(texture->assetPath, texture->flip, texture->storage, true));
				break;
			case Source::From::Distant:
				images[i].push_back(distantImage(source.paths.front(), source.most));
				break;
			case Source::From::Array:
				break;
			}
		});
		for (size_t i = 0; i < all.size(); ++i) {
			auto& [texture, source] = all[i];
			auto& read = images[i];
			if (read.empty() || !std::all_of(read.begin(), read.end(), [](const DecodedImage& image) { return image.read(); })) {
				SFE::LogsModule::Logger::LOG_ERROR("TextureHandler: %s could not be read to be made again on the device", texture->assetPath.c_str());
				continue;
			}
			switch (source.from) {
			case Source::From::File: {
				const auto desc = fileTextureDesc(read.front());
				putOnDevice(*texture, desc, std::move(read.front()), kindOf(texture->storage, desc.format));
				break;
			}
			case Source::From::Distant:
				putOnDevice(*texture, fileTextureDesc(read.front(), false, kFarCopies), std::move(read.front()), TextureStreaming::Kind::Distant);
				break;
			case Source::From::Array:
				putArrayOnDevice(*texture, read);
				break;
			case Source::From::Maker:
				break;
			}
		}
		for (auto& [texture, source] : made) {
			source.make(*texture);
		}
	}
}

SFE::Render::TextureHandle AssetsModule::TextureStreaming::makeFromCache(const std::string& cached, const uint32_t first, const char* name,
	SFE::Render::TextureDesc& desc) {
	DecodedImage image;
	if (!readCached(cached, image, { first, false }) || image.first != first || !wholeBlocks(image.width >> first, image.height >> first)) {
		return {};
	}
	desc = fileTextureDesc(image, true, name);
	std::vector<std::vector<unsigned char>> chain;
	return SFE::Engine::instance()->rhi()->createTextureLevels(fileTextureDesc(image, false, name), levelsOf(image, chain));
}

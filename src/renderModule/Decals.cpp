#include "Decals.h"

#include <fstream>
#include <string_view>

#include <json/json.h>
#include <stb_image.h>

#include "core/FileSystem.h"
#include "logsModule/logger.h"
#include "propertiesModule/SceneEvents.h"
#include "renderModule/UserFrameSet.h"

namespace SFE::Render {
	namespace {
		Math::Vec3 vec3Of(const Json::Value& a, const Math::Vec3& otherwise) {
			if (!a.isArray() || a.size() < 3) {
				return otherwise;
			}
			return { a[0].asFloat(), a[1].asFloat(), a[2].asFloat() };
		}

		// The file of the same name beside what `path` names: models/a.gltf -> models/a.decals.json.
		std::string besidePath(const std::string& path) {
			const auto dot = path.find_last_of('.');
			return (dot == std::string::npos ? path : path.substr(0, dot)) + ".decals.json";
		}

		Decal decalOf(const Json::Value& e, const uint32_t layer) {
			Decal d;
			d.picture = layer;
			d.at = vec3Of(e["at"], d.at);
			d.normal = vec3Of(e["normal"], d.normal);
			d.up = vec3Of(e["up"], d.up);
			if (e["size"].isArray() && e["size"].size() >= 2) {
				d.halfWidth = e["size"][0].asFloat() * 0.5f;
				d.halfHeight = e["size"][1].asFloat() * 0.5f;
			}
			d.halfDepth = e.get("depth", d.halfDepth * 2.f).asFloat() * 0.5f;
			d.tint = vec3Of(e["tint"], d.tint);
			d.strength = e.get("strength", d.strength).asFloat();
			d.roughness = e.get("rough", d.roughness).asFloat();
			d.metallic = e.get("metal", d.metallic).asFloat();
			d.relief = e.get("relief", d.relief).asFloat();
			d.sharp = e.get("sharp", d.sharp).asFloat();
			d.cover = e.get("cover", d.cover).asFloat();
			return d;
		}

		// Sums what falls in a texel, the colour weighted by its alpha.
		struct Texel {
			double r = 0, g = 0, b = 0, a = 0, n = 0;
			void add(const uint8_t* p, const double w = 1.0) {
				const double alpha = p[3] * w;
				r += p[0] * alpha;
				g += p[1] * alpha;
				b += p[2] * alpha;
				a += alpha;
				n += w;
			}
			void write(uint8_t* out) const {
				const double weight = a > 0.0 ? a : 1.0;
				out[0] = static_cast<uint8_t>(r / weight + 0.5);
				out[1] = static_cast<uint8_t>(g / weight + 0.5);
				out[2] = static_cast<uint8_t>(b / weight + 0.5);
				out[3] = static_cast<uint8_t>((n > 0.0 ? a / n : 0.0) + 0.5);
			}
		};

		std::string readBytes(const std::string& path) {
			std::ifstream in(FileSystem::resolve(path), std::ios::binary | std::ios::ate);
			std::string bytes(in ? static_cast<size_t>(in.tellg()) : 0u, '\0');
			in.seekg(0);
			in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
			return in ? bytes : std::string{};
		}
	}

	std::vector<uint8_t> fitDecalPicture(const uint8_t* rgba, const uint32_t width, const uint32_t height, const uint32_t side) {
		std::vector<uint8_t> out(static_cast<size_t>(side) * side * 4u, 0u);
		for (uint32_t y = 0; y < side; ++y) {
			const uint32_t y0 = static_cast<uint64_t>(y) * height / side, y1 = (std::max)(y0 + 1u, static_cast<uint32_t>((static_cast<uint64_t>(y) + 1) * height / side));
			for (uint32_t x = 0; x < side; ++x) {
				const uint32_t x0 = static_cast<uint64_t>(x) * width / side, x1 = (std::max)(x0 + 1u, static_cast<uint32_t>((static_cast<uint64_t>(x) + 1) * width / side));
				Texel texel;
				for (uint32_t v = y0; v < y1 && v < height; ++v) {
					for (uint32_t u = x0; u < x1 && u < width; ++u) {
						texel.add(rgba + (static_cast<size_t>(v) * width + u) * 4u);
					}
				}
				texel.write(out.data() + (static_cast<size_t>(y) * side + x) * 4u);
			}
		}
		return out;
	}

	std::vector<uint8_t> nextDecalLevel(const uint8_t* rgba, const uint32_t side) {
		const uint32_t half = (std::max)(side / 2u, 1u);
		std::vector<uint8_t> out(static_cast<size_t>(half) * half * 4u, 0u);
		for (uint32_t y = 0; y < half; ++y) {
			for (uint32_t x = 0; x < half; ++x) {
				Texel texel;
				for (uint32_t v = 0; v < 2u; ++v) {
					for (uint32_t u = 0; u < 2u; ++u) {
						const uint32_t sy = (std::min)(y * 2u + v, side - 1u), sx = (std::min)(x * 2u + u, side - 1u);
						texel.add(rgba + (static_cast<size_t>(sy) * side + sx) * 4u);
					}
				}
				texel.write(out.data() + (static_cast<size_t>(y) * half + x) * 4u);
			}
		}
		return out;
	}

	Decals& Decals::instance() {
		static Decals decals;
		return decals;
	}

	void Decals::declareFrame() {
		auto& set = UserFrameSet::instance();
		const auto declare = [&](const UserFrameSet::Binding binding) {
			for (const auto& b : set.declared()) {
				// Made already by a call before; by another's name, it is taken, and the set says so.
				if (b.binding == binding.binding && std::string_view(b.name) == binding.name) {
					return;
				}
			}
			set.declare(binding);
		};
		declare({ kRecordsBinding, UserFrameSet::Kind::StorageBuffer, UserFrameSet::Fill::Zero, sizeof(SfeDecal), "Decals' records" });
		declare({ kGridBinding, UserFrameSet::Kind::StorageBuffer, UserFrameSet::Fill::Zero, 16u, "Decals' grid" });
		declare({ kPicturesBinding, UserFrameSet::Kind::Texture2DArray, UserFrameSet::Fill::Zero, 0u, "Decals' pictures" });
		if (!mDeclared) {
			mDeclared = true;
			PropertiesModule::onSceneLoaded(this, [this](const PropertiesModule::SceneLoaded& scene) {
				readWorld(besidePath(scene.path));
			});
		}
	}

	uint32_t Decals::pictureLocked(const std::string& path) {
		const auto found = mPictureLayers.find(path);
		if (found != mPictureLayers.end()) {
			return found->second;
		}
		const auto layer = static_cast<uint32_t>(mPictures.size());
		mPictures.push_back(path);
		mPictureLayers.emplace(path, layer);
		return layer;
	}

	uint32_t Decals::picture(const std::string& path) {
		std::lock_guard lock(mMutex);
		return pictureLocked(path);
	}

	std::vector<Decal> Decals::parseLocked(const Json::Value& root) {
		std::vector<uint32_t> layers;
		for (const auto& path : root["pictures"]) {
			layers.push_back(pictureLocked(path.asString()));
		}
		std::vector<Decal> out;
		out.reserve(root["decals"].size());
		for (const auto& e : root["decals"]) {
			const auto index = e.get("p", 0).asUInt();
			if (index >= layers.size()) {
				LogsModule::Logger::LOG_ERROR("Decals: a decal names picture %u of %u", index, static_cast<uint32_t>(layers.size()));
				continue;
			}
			out.push_back(decalOf(e, layers[index]));
		}
		return out;
	}

	std::vector<Decal> Decals::parse(const Json::Value& root) {
		std::lock_guard lock(mMutex);
		return parseLocked(root);
	}

	uint32_t Decals::setOfModel(const std::string& modelPath) {
		if (modelPath.empty()) {
			return 0u;
		}
		const auto path = besidePath(modelPath);
		std::error_code error;
		const auto file = FileSystem::resolve(path);
		const auto written = std::filesystem::last_write_time(file, error);
		std::lock_guard lock(mMutex);
		const auto known = mModels.find(modelPath);
		if (error) {
			if (known == mModels.end()) {
				return 0u;
			}
			mSets[known->second.set - 1].clear(); // its file is gone: the set stays, empty, as entities may hold its number
			mChanged = true;
			mModels.erase(known);
			return 0u;
		}
		if (known != mModels.end() && known->second.written == written) {
			return known->second.set;
		}
		Json::Value root;
		if (!FileSystem::readJson(path, root)) {
			LogsModule::Logger::LOG_ERROR("Decals: %s does not read", path.c_str());
			return known != mModels.end() ? known->second.set : 0u;
		}
		auto decals = parseLocked(root);
		uint32_t set;
		if (known != mModels.end()) {
			set = known->second.set;
			known->second.written = written;
		}
		else {
			mSets.emplace_back();
			set = static_cast<uint32_t>(mSets.size());
			mModels.emplace(modelPath, ModelSet{ set, written });
		}
		mSets[set - 1] = std::move(decals);
		mChanged = true;
		return set;
	}

	void Decals::addToWorld(const Decal& decal) {
		std::lock_guard lock(mMutex);
		mSets[kWorld - 1].push_back(decal);
		mChanged = true;
	}

	void Decals::clearWorld() {
		std::lock_guard lock(mMutex);
		mSets[kWorld - 1].clear();
		mChanged = true;
	}

	void Decals::readWorld(const std::string& path) {
		Json::Value root;
		std::error_code error;
		const bool there = std::filesystem::exists(FileSystem::resolve(path), error) && FileSystem::readJson(path, root);
		std::lock_guard lock(mMutex);
		mSets[kWorld - 1] = there ? parseLocked(root) : std::vector<Decal>{};
		mChanged = true;
	}

	size_t Decals::worldCount() {
		std::lock_guard lock(mMutex);
		return mSets[kWorld - 1].size();
	}

	void Decals::uploadPictures(RenderHardwareInterface& rhi) {
		if (mPictures.size() > mLayers) {
			// One array, so a pixel can read any of them: made again, larger, when they outgrow it. What it held is read again.
			if (mPictureArray) {
				UserFrameSet::instance().unpublish(kPicturesBinding);
				rhi.destroyTexture(mPictureArray);
			}
			mLayers = (std::max)(8u, static_cast<uint32_t>(mPictures.size()) * 3u / 2u);
			TextureDesc desc;
			desc.width = kPictureSide;
			desc.height = kPictureSide;
			desc.depth = mLayers;
			desc.arrayLayers = mLayers;
			desc.mipLevels = mipLevelsFor(kPictureSide, kPictureSide);
			desc.dimension = TextureDimension::Array;
			desc.format = TextureFormat::RGBA8;
			desc.usage = TextureUsage::Sampled | TextureUsage::TransferDst;
			desc.debugName = "Decal pictures";
			mPictureArray = rhi.createTexture(desc);
			mUploaded = 0;
		}
		if (!mSampler && !mPictures.empty()) {
			SamplerDesc sampler;
			sampler.minFilter = FilterMode::LinearMipmapLinear;
			sampler.magFilter = FilterMode::Linear;
			sampler.addressU = AddressMode::ClampToEdge;
			sampler.addressV = AddressMode::ClampToEdge;
			sampler.maxAnisotropy = 8.f;
			mSampler = rhi.createSampler(sampler);
		}
		for (; mUploaded < mPictures.size(); ++mUploaded) {
			std::vector<uint8_t> level;
			const auto bytes = readBytes(mPictures[mUploaded]);
			int width = 0, height = 0, channels = 0;
			stbi_set_flip_vertically_on_load_thread(0);
			stbi_uc* pixels = bytes.empty() ? nullptr : stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(bytes.data()), static_cast<int>(bytes.size()), &width, &height, &channels, 4);
			if (pixels) {
				level = fitDecalPicture(pixels, static_cast<uint32_t>(width), static_cast<uint32_t>(height), kPictureSide);
				stbi_image_free(pixels);
			}
			else {
				LogsModule::Logger::LOG_ERROR("Decals: picture %s does not read", mPictures[mUploaded].c_str());
				level.assign(static_cast<size_t>(kPictureSide) * kPictureSide * 4u, 0u); // nothing shows
			}
			uint32_t side = kPictureSide;
			const uint32_t levels = mipLevelsFor(kPictureSide, kPictureSide);
			for (uint32_t mip = 0; mip < levels; ++mip) {
				rhi.updateTexture(mPictureArray, 0, 0, side, side, TextureFormat::RGBA8, level.data(), mip, mUploaded);
				if (mip + 1 < levels) {
					level = nextDecalLevel(level.data(), side);
					side = (std::max)(side / 2u, 1u);
				}
			}
		}
	}

	void Decals::prepare(RenderHardwareInterface& rhi) {
		std::lock_guard lock(mMutex);
		uploadPictures(rhi);
		auto& frame = UserFrameSet::instance();
		if (mChanged) {
			mChanged = false;
			std::vector<const std::vector<Decal>*> sets;
			sets.reserve(mSets.size());
			for (const auto& set : mSets) {
				sets.push_back(&set);
			}
			const auto streams = buildDecalStreams(sets);
			const auto send = [&](BufferHandle& buffer, size_t& capacity, const void* data, const size_t bytes, const char* name, const uint32_t binding) {
				if (bytes == 0u) {
					return;
				}
				if (!buffer || bytes > capacity) {
					if (buffer) {
						frame.unpublish(binding);
						rhi.destroyBuffer(buffer);
					}
					capacity = bytes + bytes / 2u;
					BufferDesc desc;
					desc.size = capacity;
					desc.usage = BufferUsage::Storage;
					desc.cpuAccess = CpuAccess::None;
					desc.debugName = name;
					buffer = rhi.createBuffer(desc);
				}
				rhi.updateBuffer(buffer, 0, bytes, data);
			};
			send(mRecords, mRecordsBytes, streams.records.data(), streams.records.size() * sizeof(SfeDecal), "Decals' records", kRecordsBinding);
			send(mGrid, mGridBytes, streams.grid.data(), streams.grid.size() * sizeof(uint32_t), "Decals' grid", kGridBinding);
		}
		if (mRecords) {
			frame.publish(kRecordsBinding, mRecords);
		}
		if (mGrid) {
			frame.publish(kGridBinding, mGrid);
		}
		if (mPictureArray) {
			frame.publish(kPicturesBinding, mPictureArray, mSampler);
		}
	}

	void Decals::destroy(RenderHardwareInterface& rhi) {
		std::lock_guard lock(mMutex);
		auto& frame = UserFrameSet::instance();
		frame.unpublish(kRecordsBinding);
		frame.unpublish(kGridBinding);
		frame.unpublish(kPicturesBinding);
		if (mRecords) {
			rhi.destroyBuffer(mRecords);
			mRecords = {};
		}
		if (mGrid) {
			rhi.destroyBuffer(mGrid);
			mGrid = {};
		}
		if (mPictureArray) {
			rhi.destroyTexture(mPictureArray);
			mPictureArray = {};
		}
		if (mSampler) {
			rhi.destroySampler(mSampler);
			mSampler = {};
		}
		mRecordsBytes = mGridBytes = 0;
		mLayers = mUploaded = 0;
		mChanged = true; // all of it goes again to a renderer made after this one
	}

	const char* Decals::commandHelp() {
		return "A decal laid on the ground in the world (Render::Decals): {\"picture\": \"decals/x.png\", \"at\": [x, y, z], \"normal\": [0, 1, 0], "
			"\"up\": [0, 0, 1], \"size\": [wide, high], \"depth\": metres, \"tint\": [r, g, b], \"strength\": s, \"rough\": r, \"metal\": m, "
			"\"relief\": h, \"sharp\": s, \"cover\": c}; {\"clear\": true} takes them all off; {} says how many there are.";
	}

	std::string Decals::command(const Json::Value& args) {
		if (!args.isObject() || args.empty()) {
			return "decals in the world: " + std::to_string(worldCount());
		}
		if (args.get("clear", false).asBool()) {
			clearWorld();
			return "decals in the world: none";
		}
		if (!args["picture"].isString()) {
			return "not laid: it names no picture";
		}
		addToWorld(decalOf(args, picture(args["picture"].asString())));
		return "decals in the world: " + std::to_string(worldCount());
	}
}

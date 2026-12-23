#pragma once
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "renderModule/DecalGrid.h"
#include "rhi/RenderHardwareInterface.h"

namespace Json { class Value; }

namespace SFE::Render {
	// Pictures laid on surfaces (rust, chipped paint, stains, a painted sign), drawn where a surface works out its colour
	// (sfe_decals.glsl), so that they take the light, the shadows and whatever the application lays over the surface like
	// the surface itself, need no pass of their own, and reach nothing but what they were laid on.
	//
	// Decals come in sets. A model's set is in the model as it rests (vRest), so a decal rides on the part it lies on as
	// the part turns; the file beside the model, <model>.decals.json, is that set, for every entity of the model. The
	// world's set (kWorld) is in world space, for a ground shader to read: the file beside the scene,
	// <scene>.decals.json, then whatever is added. See content docs: docs/decals.md.
	//
	// Their data goes by the user frame set, in bindings of the engine's own there (UserFrameSet::declareOwn).
	class Decals {
	public:
		static constexpr uint32_t kRecordsBinding = 96; // storage buffer, SfeDecal
		static constexpr uint32_t kGridBinding = 97;    // storage buffer, DecalStreams::grid
		static constexpr uint32_t kPicturesBinding = 98;// sampler2DArray
		static constexpr uint32_t kWorld = 1;           // the world's set
		static constexpr uint32_t kPictureSide = 512;   // every picture is made this size, its levels below it

		static Decals& instance();

		// RenderSystem, before the frame set is made: its bindings, and the world's file taken at each scene.
		void declareFrame();

		// The set of the decals beside a model, its file read again when it has changed; 0 for none.
		uint32_t setOfModel(const std::string& modelPath);
		// The layer of a picture (a path under the content root), read and sent to the GPU at the next frame.
		uint32_t picture(const std::string& path);

		// The world's set.
		void addToWorld(const Decal& decal);
		void clearWorld();
		void readWorld(const std::string& path); // a decals file; emptied when there is none
		size_t worldCount();

		// A file's decals: {"pictures": [paths], "decals": [{"p": index in pictures, "at": [x, y, z], "normal": [x, y, z],
		// "up": [x, y, z], "size": [wide, high], "depth": metres, "tint": [r, g, b], "strength": s, "rough": r, "metal": m,
		// "relief": h, "sharp": s, "cover": c}]}. One whose picture is not listed is left out, and logged.
		std::vector<Decal> parse(const Json::Value& root);

		// Once a frame, before the frame set is written: new pictures and changed sets sent to the GPU, and published.
		void prepare(RenderHardwareInterface& rhi);
		// ~RenderSystem, with the RHI still there.
		void destroy(RenderHardwareInterface& rhi);

		// The bridge's "decal" command.
		std::string command(const Json::Value& args);
		static const char* commandHelp();

	private:
		struct ModelSet {
			uint32_t set = 0;
			std::filesystem::file_time_type written{};
		};
		uint32_t pictureLocked(const std::string& path);
		std::vector<Decal> parseLocked(const Json::Value& root);
		void uploadPictures(RenderHardwareInterface& rhi);

		std::mutex mMutex;
		std::vector<std::vector<Decal>> mSets{ {} }; // [0] is the world's: a set's number is its place + 1
		std::unordered_map<std::string, ModelSet> mModels;
		std::vector<std::string> mPictures;
		std::unordered_map<std::string, uint32_t> mPictureLayers;
		bool mChanged = false;
		bool mDeclared = false;

		TextureHandle mPictureArray{};
		SamplerHandle mSampler{};
		uint32_t mLayers = 0;
		uint32_t mUploaded = 0;
		BufferHandle mRecords{};
		BufferHandle mGrid{};
		size_t mRecordsBytes = 0;
		size_t mGridBytes = 0;
	};

	// A picture of `width` by `height` RGBA8 made `side` square, each texel the average of what falls in it, weighted by
	// alpha so that what is outside the picture's shape does not bleed its colour in.
	std::vector<uint8_t> fitDecalPicture(const uint8_t* rgba, uint32_t width, uint32_t height, uint32_t side);
	// The next level down of a square RGBA8 picture, by the same rule.
	std::vector<uint8_t> nextDecalLevel(const uint8_t* rgba, uint32_t side);
}

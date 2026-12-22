#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "rhi/RenderHardwareInterface.h"

namespace Json { class Value; }

namespace AssetsModule {
	class Texture;

	// What the device holds of each texture read from image files: which ones, how many of their levels, how much video
	// memory, and which models hold them. And a model's material textures streamed: each holds on the device only the
	// levels the screen asks of it, inside a pool of set size (Params "Textures"), the finer ones read from the cache as
	// the copies using it come near, let go of as they go far.
	//
	// What is asked: the scene's culls measure it on the GPU every few frames (GpuScene::measureNeed): for each
	// material, the most pixels a unit of its mesh's UV covers on screen at the nearest any of its copies stands, in every
	// direction, less a lead for how fast the camera moves. A pass drawing copies of materials by itself tells the same of
	// them (Copies). A texture asks for as many texels across as the most of its materials do (TextureStreamingPlan.h); a
	// material held by anything whose copies are not measured or told holds its textures whole; a Held holds what it names
	// whole, or as finely as it says it draws it (a bake).
	//
	// How levels change: the levels wanted are read from the cache on a worker, made a texture of their own there, and
	// traded with what the texture's handle holds (RenderHardwareInterface::exchangeTextures), the old ones let go of once
	// no frame in flight reads them. Nothing that draws with the handle notices but the picture. A model's texture is made
	// with its tail alone, the levels no larger than Params Textures/tail, which are always there.
	namespace TextureStreaming {
		// How a texture read from files is on the device.
		enum class Kind : uint8_t {
			Whole,   // a picture that is no model's (a pass's, the interface's), every level
			Array,   // a texture array (TextureHandler::loadTextureArray), every level of every layer
			Distant, // a copy of a model's texture's small levels (distantTexture): streamed within them as a Model is
			Model,   // a model's material texture (TextureStorage::Streamed): streamed where it has a cache to read from
		};
		const char* kindName(Kind kind);

		// TextureHandler: `texture` put on the device, `desc` its whole chain, the levels from `first` on of it made (a
		// model's texture with its tail alone, firstMade); `cached` the file its levels are read from, empty for one that
		// is not streamed. Any thread.
		void made(Texture& texture, const SFE::Render::TextureDesc& desc, Kind kind, uint32_t first = 0, const std::string& cached = {});
		// TextureHandler: its image let go of (releaseTexture). Any thread.
		void released(Texture& texture);
		// TextureHandler, as the device is let go of (Render::DeviceLife): no read or plan on its way after it returns, and
		// nothing the device held remembered -- every texture told again as it is made on the next one (made).
		void letGoOfDevice();
		// ModelLoader: the textures the model `path` holds now; none once it lets go of them (releaseModel). Any thread.
		void heldBy(const std::string& model, const std::vector<Texture*>& textures);
		// TextureHandler: the first level a model's texture of this size is made with: the first of its tail, whose larger
		// side is no more than Params Textures/tail texels; 0 while streaming is off. Any thread.
		uint32_t firstMade(uint32_t width, uint32_t height);
		// TextureHandler::reloadChanged: a streamed texture's file was written since and its levels are now in `cached`: the
		// levels it holds read again from there. False for one that is not streamed, reloaded as it was. Any thread.
		bool reread(Texture& texture, const std::string& cached);
		// Defined with the cache, whose format it reads (TextureHandler.cpp): the levels of `cached` from `first` down made a
		// texture on the calling thread, counted as `name` (TextureDesc::debugName), `desc` set to the whole chain's as the
		// file has it. Empty where the file is not whole that far.
		SFE::Render::TextureHandle makeFromCache(const std::string& cached, uint32_t first, const char* name, SFE::Render::TextureDesc& desc);

		// What a material's texture asks for, per pixel of what is measured.
		struct TextureUse {
			uint32_t texture = 0; // its handle's id
			float perUv = 0.f;    // texels across per pixel a unit of the mesh's UV covers: 1 over the material's UV scale
			float perMetre = 0.f; // per pixel a metre covers: a layer laid by the world's position, its metres
		};
		// GpuMaterialTable: entry `index` is a material of `uses` from now on. Any thread.
		void material(uint32_t index, std::vector<TextureUse> uses);
		// GpuMaterialTable: entry `index` held `refs` times, `measuredRefs` of them by what measures or tells its copies (the
		// scene's culls, a pass's Copies): the others draw it by themselves and tell nothing, so it holds its textures whole.
		// refs 0: let go of. Any thread.
		void materialHeld(uint32_t index, uint32_t refs, uint32_t measuredRefs);

		// What GpuScene::measureNeed is to measure this frame, from the camera at `eye` on a screen whose metre a metre
		// away covers `pixelsPerMetre`: materials 0 for nothing (streaming off, or a frame between two measures). The lead
		// is how far the camera moves in Params Textures/leadSeconds at its speed now. The device's thread, once a frame.
		struct Measure {
			float eye[3]{};
			float pixelsPerMetre = 0.f;
			float lead = 0.f;
			float nearest = 0.f;
			uint32_t materials = 0;
		};
		Measure measure(const float eye[3], float pixelsPerMetre);
		// GpuScene::measureNeed: what a measure gave, four words a material as gpu_need.cs writes them, of the
		// world of `frame` (SFE::Pending's). Plans what to read and let go of next, on a worker. The device's thread.
		void measured(const uint32_t* words, uint32_t count, uint64_t frame);
		// A measure asked for (Measure::materials) that could not be made on `frame`: what is asked stays as the last told,
		// and nothing more is to be learnt of that frame's world.
		void unmeasured(uint64_t frame);

		// One material's copies a pass draws by itself, as Copies tells them: its GpuMaterialTable index, its mesh's metres a
		// UV unit spans (GpuMesh::uvMetres) and the copy's scale, and the metres from the eye to the nearest point of the
		// nearest copy, and of the nearest drawn on the last frame (under 0: none drawn).
		struct Copy {
			uint32_t material = 0;
			float metresPerUv = 0.f;
			float scale = 1.f;
			float distance = 0.f;
			float seen = -1.f;
		};
		// What a pass drawing copies of materials by itself, not through the scene's culls (small things drawn in runs of its
		// own), tells of them, so their textures are asked for as a scene's copies there would ask (gpu_need.cs's
		// rule, on the last measure's screen and lead). The pass holds the materials measured (GpuMaterialTable::acquire);
		// what it tells holds until it tells again or this goes. Any thread.
		class Copies {
		public:
			Copies();
			~Copies();
			Copies(const Copies&) = delete;
			Copies& operator=(const Copies&) = delete;
			// Whether a tell is due: streaming on, and Params Textures/measure every frames since the last (measure's frames).
			bool due() const;
			// All its copies now, a Copy a material and mesh: those it told before and tells no more ask for nothing.
			void tell(const std::vector<Copy>& copies);

		private:
			uint32_t mId = 0;
			uint64_t mTold = 0; // the frame of the last tell; 0: never
		};

		// A material something draws by itself for a while, by its GpuMaterialTable index, and the most pixels a unit of its
		// mesh's UV and a metre cover there.
		struct Drawn {
			uint32_t material = 0;
			float perUv = 0.f;
			float perMetre = 0.f;
		};

		// Textures something draws by itself, not through the scene's culls, held while this is, whatever the budget: named by
		// themselves whole, every level read in; by the materials drawn (an impostor's bake) as finely as those pixels show
		// them. Any thread.
		class Held {
		public:
			Held() = default;
			explicit Held(const std::vector<SFE::Render::TextureHandle>& textures);
			explicit Held(const std::vector<Drawn>& materials);
			~Held();
			Held(Held&& other) noexcept;
			Held& operator=(Held&& other) noexcept;
			Held(const Held&) = delete;
			Held& operator=(const Held&) = delete;
			// Whether every one of them has all the levels held on the device.
			bool ready() const;

		private:
			void release();
			// By handle id, the texels across held: infinite for the whole.
			std::vector<std::pair<uint32_t, float>> mTextures;
		};

		// The streamed textures shown coarser than they are asked for, or to be read again: none once every one shows as
		// finely as asked (levels no longer asked for are let go of later, and not counted). What they are asked for is the
		// last plan's, by a measure of the world of some frames before (SFE::Pending).
		size_t pending();

		// One texture as the device holds it.
		struct Row {
			std::string path;
			Kind kind = Kind::Whole;
			uint32_t width = 0;  // its first level, the largest
			uint32_t height = 0;
			uint32_t layers = 1;
			uint32_t levels = 0; // in its whole chain
			uint32_t first = 0;  // the first of them on the device
			uint32_t wanted = 0; // the first the screen asks for (streamed only)
			float need = 0.f;    // the texels across its users ask for, all and those seen on the last frame (streamed only)
			float seen = 0.f;
			bool streamed = false;
			bool pinned = false; // held whole by something that tells no need
			SFE::Render::TextureFormat format = SFE::Render::TextureFormat::RGBA8;
			uint64_t bytes = 0;      // what it takes on the device now
			uint64_t wholeBytes = 0; // what all its levels would
			std::vector<std::string> models; // the models holding it, by path
		};
		// Every texture read from files that is on the device, the largest first. Any thread.
		std::vector<Row> rows();
		// Where a texture's file is, for the sums by folder: its first two folders ("models/props").
		std::string folderOf(const std::string& path);

		// The bridge command "textures" (Engine::addRuntimeCommands): its help, and what it answers.
		const char* commandHelp();
		std::string command(const Json::Value& args);
		// The debug window "Textures" (the menu Engine).
		void panel();
	}
}

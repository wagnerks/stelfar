#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "mathModule/Forward.h"
#include "systemsModule/SystemBase.h"

struct ma_engine;
struct ma_resource_manager;
struct ma_resource_manager_data_source;
struct ma_sound;

namespace SFE::SystemsModule {
	// Plays AudioSourceComponents, one-shot sounds and the voices other systems drive through miniaudio, heard from the
	// AudioListenerComponent or, without one, the current camera. Runs on the main thread after the camera has moved.
	// Every sound it plays is one of its voices, whatever started it: each goes through a low-pass filter of its own, and
	// one in the world is heard past what stands between it and the listener (setObstacles) and through the walls of the
	// room the listener is in (setEnclosure).
	//
	// A sound in the world is heard through Steam Audio from the direction it comes from (an HRTF, for headphones),
	// duller the further off it is, with the reverb after it: see Settings.
	//
	// On the None backend, or when there is no audio device, it mixes into nothing: sounds start and report
	// playing, but never advance, so a sound that does not loop never ends there. Steam Audio is not started there.
	class AudioSystem : public ecss::System {
	public:
		AudioSystem();
		~AudioSystem() override;

		void update(float dt) override;

		// How sounds in the world are heard, to compare by ear: numbers of the registry (Params, group "Audio", registered
		// in AudioSystem.cpp), 1 on and 0 off. Read every frame.
		struct Settings {
			// Through the HRTF, from where each sound is. Off: as before, panned by miniaudio, and without the reverb
			// and the air absorption, which come on the same path.
			float hrtf = 1.f;
			// How loud the reverb is under the sounds it follows. A voice started without it (VoiceParams::reverb off)
			// has none.
			float reverb = 0.2f;
			// Far sounds duller: the air takes their highs first.
			float airAbsorption = 1.f;
		};
		Settings settings;

		// Fire and forget, at a point in the world.
		void playOneShot(std::string_view path, const Math::Vec3& pos, float volume = 1.f);
		// Fire and forget, a piece of a recording: `length` seconds from `start`, faded at both ends.
		void playSlice(std::string_view path, float start, float length, const Math::Vec3& pos, float volume, float pitch);
		// The separate hits in a recording of one sound after another -- the steps in a recording of someone walking
		// -- as start and length in seconds, each at most `maxLength` long. Decodes the file; cache what it returns.
		std::vector<std::pair<float, float>> findHits(std::string_view path, float maxLength);
		// The separate calls in a recording of one call after another -- a bird's songs, a fox's barks, a woodpecker's
		// drumming -- each running on until it falls silent for `gap` seconds, as start and length, at most `maxLength`.
		// Decodes the file; cache what it returns.
		std::vector<std::pair<float, float>> findCalls(std::string_view path, float gap, float maxLength);
		bool isPlaying(ecss::EntityId entity) const;

		// What stands between the listener and a sound in the world, as whatever knows of it tells: how many things lie
		// across the straight way from `listener` to `sound` -- a forest's trees, a wall -- each leaving a share of the sound
		// and less of its highs (obstructed). Asked on the main thread, of every sound in the world once a Params Audio
		// "obstacle look" seconds, and of each as it starts; what all those set say is added up. One for each `owner`: set
		// again it is replaced, set empty it is taken away (as its owner goes).
		using Obstacles = std::function<float(const Math::Vec3& listener, const Math::Vec3& sound)>;
		void setObstacles(const void* owner, Obstacles obstacles);
		// What of a sound gets past `obstacles` things between it and the listener: its volume times `gain`, and none of it
		// above `cutoff` Hz (Params Audio "obstacle gain", "obstacle highs", "obstacle least highs"). None: all of it.
		struct Obstructed {
			float gain = 1.f;
			float cutoff = 20000.f;
		};
		static Obstructed obstructed(float obstacles);
		// How many things stand between a voice and the listener as it is heard now (eased over a look to what was last
		// found, so it is never heard to step); 0 for one not in the world, or gone.
		float obstaclesOf(uint32_t voice) const;

		// Voices: sounds another system drives itself, each through a low-pass filter of its own. `stream` for long loops.
		// 0 when the file cannot be opened.
		struct VoiceParams {
			Math::Vec3 pos{};
			float volume = 1.f;
			float minDistance = 1.f;
			float maxDistance = 100.f;
			float cutoff = 20000.f; // Hz
			float pitch = 1.f;      // and speed: a wheel's or a motor's turning heard faster
			bool spatial = true;
			// Off: none of the reverb on it, for music and the UI.
			bool reverb = true;
		};
		// `at`: how far into the recording it starts, 0..1 of its length -- copies of one loop heard from several places
		// at once, each from a place of its own, so they are not heard as one. From the start where its length is not
		// known.
		uint32_t startVoice(std::string_view path, bool loop, bool stream, float at = 0.f);
		// How far into its recording a voice plays now, 0..1 of its length; 0 for none, or one whose length is not known.
		float voiceAt(uint32_t voice) const;
		// A voice of a piece of a recording, as playSlice plays one, but moved like any voice -- with what makes it, a
		// thing flying by: `length` seconds from `start` at `pitch` (give setVoice the same), then it ends.
		uint32_t startSlice(std::string_view path, float start, float length, float pitch);
		// How many recordings are held decoded.
		size_t recordingsHeld() const { return mResident.size(); }
		void setVoice(uint32_t voice, const VoiceParams& params);
		// A voice that does not loop has played to its end (a slice, its piece), or is gone.
		bool voiceEnded(uint32_t voice) const;
		void stopVoice(uint32_t voice);
		void setMasterVolume(float volume);
		float masterVolume() const { return mMasterVolume; }

		// A room the listener is in -- a vehicle's cabin, a hut -- as a box: its middle and axes (`frame`), its size
		// inside, metres, and `walls`, kg a square metre of the lightest of them, which most of the sound comes through
		// (a tent's canvas 0.6, sheet steel 7). Every sound in the world outside the box is heard through the walls: its
		// lows as they are, its highs held back the more the heavier the walls are (the mass law), and the room ringing
		// at its own notes (its sides' lowest modes). A sound inside the box, and one not in the world (music, the UI), is
		// heard as it is. `walls` 0: the open air.
		struct Enclosure {
			Math::Mat4 frame{ 1.f };
			Math::Vec3 size{};
			float walls = 0.f;
		};
		// The room the listener is in now, set each frame by whatever puts them there; a default one for the open air.
		void setEnclosure(const Enclosure& enclosure);
		// Whether a voice is heard through the walls of the room the listener is in, as it was last set.
		bool behindWalls(uint32_t voice) const;
		// The parts of it: whether `at` is outside the room's box (never in the open air); above what frequency walls of
		// `walls` kg/m2 hold back sound, 6 dB an octave more each octave (the mass law's loss, 20 log10(f m) - 47 dB, is
		// nothing there); a box's lowest notes along its three sides, the speed of sound over twice each, 0 for none.
		static bool outside(const Enclosure& enclosure, const Math::Vec3& at);
		static float wallsCorner(float walls);
		static Math::Vec3 modesOf(const Math::Vec3& size);

	private:
		struct EngineDeleter { void operator()(ma_engine* engine) const; };
		struct ResourcesDeleter { void operator()(ma_resource_manager* resources) const; };
		struct SoundDeleter { void operator()(ma_sound* sound) const; };
		using Sound = std::unique_ptr<ma_sound, SoundDeleter>;
		struct DataDeleter { void operator()(ma_resource_manager_data_source* data) const; };
		using Data = std::unique_ptr<ma_resource_manager_data_source, DataDeleter>; // what a sound reads its recording by

		// A node of miniaudio's graph that hears one sound through Steam Audio, and Steam Audio's part of the mix with
		// a pool of them made up front. In AudioSystem.cpp.
		struct Ear;
		struct Spatial;
		struct SpatialDeleter { void operator()(Spatial* spatial) const; };

		// The chain the sounds outside the room go through, the walls and the room's ringing: in AudioSystem.cpp.
		struct Walls;
		struct WallsDeleter { void operator()(Walls* walls) const; };

		struct Voice;
		// An AudioSourceComponent playing: the voice it plays as.
		struct Source {
			uint32_t voice = 0;
			std::string path;
			bool stream = false;
			uint64_t seenFrame = 0;
		};

		// A recording opened on a worker, whoever asked going on meanwhile: reading its file, finding how long it is and
		// decoding it take longer than a frame has. A file's resident's, or a stream's own; null where there is none at
		// `path`, or it is known to be no recording.
		struct Opening;
		std::shared_ptr<Opening> opened(std::string_view path, bool stream);
		// The opening itself, on any thread: back once all of it is decoded, or a stream's first seconds are.
		Data open(const std::string& file, uint32_t flags) const;
		// Those the workers are done with taken from them.
		void openings();
		// The recordings not asked for in a while let go of.
		void releaseResidents();
		// Which part of its recording a voice plays, and how: from its start on, or a slice of it.
		struct Part {
			float at = 0.f;     // a share of the recording, to start from
			float start = 0.f;  // of a slice: seconds
			float length = 0.f; // seconds, 0 for no slice
			float pitch = 1.f;
		};
		// A voice begun, its recording opened.
		void begin(Voice& voice);
		// It has played to its end: never one still waiting for its recording.
		static bool ended(const Voice& voice);
		void updateListener();
		// Sends a playing voice on through an ear or straight to the device, as the settings and the voice have it,
		// and turns its ear towards it; through the walls first when it sounds outside the room the listener is in.
		void route(Voice& voice);
		// A voice of the recording at `path`, begun as soon as that is there, at no volume until it is set: its id, 0 for
		// none (opened).
		uint32_t addVoice(std::string_view path, bool stream, bool loop, const Part& part);
		// A voice set as its owner asks (VoiceParams), and heard past what stands between it and the listener.
		void set(Voice& voice, const VoiceParams& params);
		// Its sound made as it was asked to be; nothing while it has none.
		void apply(Voice& voice);
		// Outside the room the listener is in.
		bool behind(const Voice& voice) const;
		// Its volume and filter as asked, less what stands between (obstructed).
		void heard(Voice& voice);
		// How many things stand between the listener and `at` (setObstacles).
		float obstaclesAt(const Math::Vec3& at) const;
		// A sound played once and let go of: a voice of its own, taken away when it ends.
		void startOneShot(std::string_view path, const Math::Vec3& pos, float volume, const Part& part);
		// A sound set to play `length` seconds from `start` at `pitch`, faded in and out.
		void cut(ma_sound* sound, float start, float length, float pitch);

		// What decodes the sounds and keeps their data (the engine's own would keep it as float at the device's rate):
		// declared before the engine, which uses it, so it is destroyed after it.
		std::unique_ptr<ma_resource_manager, ResourcesDeleter> mResources;
		// Declared before every sound so it is destroyed after them: each is uninitialised against it.
		std::unique_ptr<ma_engine, EngineDeleter> mEngine;
		// Destroyed after every sound and every ear and the reverb, which may feed it, and before the engine.
		std::unique_ptr<Walls, WallsDeleter> mWalls;
		Enclosure mEnclosure;
		bool mReverbWalled = false;
		// Destroyed after every sound, which may feed its ears, and before the engine its nodes belong to.
		std::unique_ptr<Spatial, SpatialDeleter> mSpatial;
		// The data of each file played decoded. miniaudio shares a file's decoded data between its sounds but frees it with
		// the last of them, so each step of a walk would decode its recording again. It is decoded on a worker as it is
		// first asked for, the voice that asked waiting for it (Voice::opening): a hit's by the next frame, a minute's in
		// some tens of milliseconds; and let go of once nothing has asked for it for a while (Params Audio/keepDecoded).
		struct Resident {
			std::shared_ptr<Opening> opened;
			double askedAt = 0.0; // mClock
		};
		std::unordered_map<std::string, Resident> mResident;
		std::vector<std::shared_ptr<Opening>> mOpenings; // on the workers now
		std::unordered_set<std::string> mNoStream;       // files that would not open as streams
		double mResidentsLookedAt = 0.0;
		std::unordered_map<ecss::EntityId, Source> mSources;
		struct VoiceDeleter { void operator()(Voice* voice) const; };
		std::unordered_map<uint32_t, std::unique_ptr<Voice, VoiceDeleter>> mVoices;
		uint32_t mNextVoice = 1;
		uint64_t mFrame = 0;
		bool mStoppedHere = false; // the device stopped with the world (WorldStop)
		double mClock = 0.0; // seconds of update's, the world's own (none while it is stopped)
		std::vector<std::pair<const void*, Obstacles>> mObstacles;
		float mMasterVolume = 1.f;
	};
}

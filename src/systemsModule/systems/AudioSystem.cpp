#include "AudioSystem.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <miniaudio.h>
#include <extras/nodes/ma_reverb_node/ma_reverb_node.h>
#include <phonon.h>

#include "CameraSystem.h"
#include "componentsModule/AudioListenerComponent.h"
#include "componentsModule/AudioSourceComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "core/FileSystem.h"
#include "core/Params.h"
#include "core/WorldStop.h"
#include "debugModule/Profiler.h"
#include "logsModule/logger.h"
#include "mathModule/VectorOperations.h"
#include "multithreading/Tasks.h"
#include "rhi/GraphicsBackend.h"
#include "systemsModule/HeardRecorder.h"
#include "windowsModule/Window.h"

namespace SFE::SystemsModule {
	namespace {
		// Steam Audio works in whole blocks of samples. The device is asked for blocks of this size, so miniaudio's graph
		// runs one block at a time, and Steam Audio is given the size the graph then has: about 5 ms at 48 kHz.
		constexpr ma_uint32 kBlock = 256;
		// Sounds heard through the HRTF at once. One more is panned by miniaudio until an ear is free.
		constexpr size_t kEars = 48;
		// The reverb, on verblib's scales of 0 to 1: about a second long, its highs dying first, as among leaves.
		// Numbers to tune (Params), read when Steam Audio's part of the mix is made: verblib's parameters are not for
		// changing under the audio thread.
		float& kRoomSize = Params::value("Audio", "reverb room size", 0.4f, { .help = "How long the reverb rings, on "
			"verblib's scale of 0 to 1. Read when the sound starts.", .min = 0.f, .max = 1.f });
		float& kDamping = Params::value("Audio", "reverb damping", 0.5f, { .help = "How much sooner the reverb's highs die, "
			"on verblib's scale of 0 to 1. Read when the sound starts.", .min = 0.f, .max = 1.f });
		// A room the listener is in rings at its own notes (AudioSystem::Enclosure): this much louder at each, so narrow.
		// Soft walls (a tent) ring little and broad. Read whenever the room is set.
		float& kRing = Params::value("Audio", "room ring", 5.f, { .help = "dB: how much louder a room the listener is in "
			"(a vehicle's cabin) makes what comes in through its walls at each of its own lowest notes.", .min = 0.f, .max = 15.f });
		float& kRingWidth = Params::value("Audio", "room ring q", 2.5f, { .help = "How narrow each of a room's own notes "
			"is (the filter's Q): soft walls ring broad, hard ones narrow.", .min = 0.5f, .max = 10.f });
		constexpr float kSpeedOfSound = 343.f;
		// What stands between a sound in the world and the listener (AudioSystem::setObstacles): what each thing across the
		// way leaves of it, and of its highs. Read every frame.
		float& kObstacleGain = Params::value("Audio", "obstacle gain", 0.9f, { .help = "What of a sound's volume each "
			"thing between it and the listener (a tree, a wall) leaves.", .min = 0.f, .max = 1.f });
		float& kObstacleHighs = Params::value("Audio", "obstacle highs", 0.8f, { .help = "What of the highest a sound is "
			"heard up to each thing between it and the listener leaves: 0.8, 16 kHz past one, 10 past two.", .min = 0.f, .max = 1.f });
		float& kObstacleLeastHighs = Params::value("Audio", "obstacle least highs", 700.f, { .help = "Hz: the dullest "
			"what stands between a sound and the listener makes it, however much does.", .min = 20.f, .max = 20000.f });
		float& kObstacleLook = Params::value("Audio", "obstacle look", 0.2f, { .help = "Seconds between looks at what "
			"stands between each sound in the world and the listener; what is heard eases to what is found over one.",
			.min = 0.02f, .max = 2.f });
		constexpr float kAllHighs = 20000.f;

		void setPosition(ma_sound* sound, const Math::Vec3& pos) {
			ma_sound_set_position(sound, pos.x, pos.y, pos.z);
		}

		// The volume the engine's output is heard at, `master` the master volume: none while the engine's window is
		// hidden -- a test's, a capture's, an application served to tools unseen -- whose sounds go on as ever but reach
		// no one; all of it while the window is shown, by itself or embedded in a host. Whether it is shown is the window
		// system's own flag as it is now (on Windows IsWindowVisible, which any thread may ask).
		float heardVolume(const float master) {
			const auto* window = Engine::instance()->getWindow();
			return window && window->isVisible() ? master : 0.f;
		}

		// Whether what is mixed reaches the device: not a hidden window's, mixed at its volume only for who records it.
		std::atomic<bool> reaches{ true };

		void mixed(void* engine, float* mix, const ma_uint64 frames) {
			const auto* of = static_cast<const ma_engine*>(engine);
			const auto channels = ma_engine_get_channels(of);
			HeardRecorder::take(mix, frames, channels, ma_engine_get_sample_rate(of));
			if (!reaches.load(std::memory_order_relaxed)) {
				std::fill_n(mix, frames * channels, 0.f);
			}
		}
	}

	void AudioSystem::EngineDeleter::operator()(ma_engine* engine) const {
		ma_engine_uninit(engine);
		delete engine;
	}

	namespace {
		bool streams(const ma_resource_manager_data_source& data) {
			return (data.flags & MA_RESOURCE_MANAGER_DATA_SOURCE_FLAG_STREAM) != 0;
		}

		// Whether every job asked for a recording's data is counted over (letGo).
		bool jobsOver(ma_resource_manager_data_source& data) {
			const auto over = [](auto& counts) {
				return std::atomic_ref(counts.executionPointer).load(std::memory_order_acquire)
					== std::atomic_ref(counts.executionCounter).load(std::memory_order_acquire);
			};
			return streams(data) ? over(data.backend.stream) : over(data.backend.buffer);
		}

		// A recording's data let go of. The thread that loads it counts each of its jobs over in the data itself, as the last
		// it does -- after it has said the data is there, or gone: let go of as soon as that is said, as miniaudio does with
		// what it opens itself, the count went into memory that was another's by then. So a sound's data is the system's own
		// (open), and goes once every job of it is counted over; the job a stream goes by is not counted, and says so last.
		void letGo(ma_resource_manager_data_source* data) {
			ma_resource_manager_data_source_uninit(data);
			while (!streams(*data) && !jobsOver(*data)) {
				std::this_thread::yield();
			}
			delete data;
		}

		// The same on a worker: a stream's data is waited for till the one thread that reads the recordings comes to it,
		// past all it was asked before -- up to 25 ms, a wind's or a wood's loop let go of as one walks out of it.
		struct LetGo {
			std::mutex mutex;
			std::vector<Tasks::Handle> going; // under it: those not over yet, for the resources to wait for
		};

		LetGo& letGoing() {
			static LetGo it;
			return it;
		}

		void letGoAside(ma_resource_manager_data_source* data) {
			auto going = Tasks::run([data] { letGo(data); }, Tasks::Priority::Background, "Sound's recording let go");
			if (!going.valid()) {
				letGo(data); // the workers stop: the end of the program
				return;
			}
			auto& all = letGoing();
			std::lock_guard lock(all.mutex);
			std::erase_if(all.going, [](const Tasks::Handle& one) { return one.ready(); });
			all.going.push_back(std::move(going));
		}
	}

	void AudioSystem::ResourcesDeleter::operator()(ma_resource_manager* resources) const {
		// What is still being let go of is theirs.
		std::vector<Tasks::Handle> going;
		{
			auto& all = letGoing();
			std::lock_guard lock(all.mutex);
			going.swap(all.going);
		}
		for (const auto& one : going) {
			one.wait();
		}
		ma_resource_manager_uninit(resources);
		delete resources;
	}

	void AudioSystem::DataDeleter::operator()(ma_resource_manager_data_source* data) const {
		letGoAside(data);
	}

	void AudioSystem::SoundDeleter::operator()(ma_sound* sound) const {
		auto* data = sound->pResourceManagerDataSource;
		ma_sound_uninit(sound);
		delete sound;
		if (data) {
			letGoAside(data);
		}
	}

	// One sound heard through Steam Audio: a node between the sound and the device. It takes the sound to one channel,
	// dulls it by the air it crossed (the direct effect, for its air absorption alone: miniaudio already makes it quieter
	// with distance, as it does every sound) and turns it into what each ear hears from where it is (the binaural effect,
	// the HRTF). Its second output is the dulled sound before the HRTF, for the reverb.
	//
	// The main thread aims it and the audio thread processes it: everything the audio thread reads of it is an atomic of
	// its own, and only the audio thread touches its effects once they are made.
	struct AudioSystem::Ear {
		// First: miniaudio takes the ear's address for its node.
		ma_node_base base{};
		IPLHRTF hrtf = nullptr;
		IPLBinauralEffect binaural = nullptr;
		IPLDirectEffect direct = nullptr;
		bool ready = false;
		// Whether a sound has it, the main thread's alone.
		bool taken = false;
		// A block each: the sound in one channel, and what the left and the right ear hear of it.
		std::vector<float> mono;
		std::vector<float> left;
		std::vector<float> right;
		// From the listener towards the sound, in the listener's own axes: x right, y up, -z ahead.
		std::atomic<float> x{ 0.f };
		std::atomic<float> y{ 0.f };
		std::atomic<float> z{ -1.f };
		// The share of each band, low to high, that the air lets through.
		std::atomic<float> air[IPL_NUM_BANDS];
		// 1 into the reverb, 0 kept dry.
		std::atomic<float> send{ 0.f };
		// Set as it is taken: the last sound's tail is cleared out of the effects before the new sound is heard.
		std::atomic<bool> fresh{ false };

		~Ear();
		void release();
		static void process(ma_node* node, const float** in, ma_uint32* frameCountIn, float** out, ma_uint32* frameCountOut);
	};

	AudioSystem::Ear::~Ear() {
		// Off the graph first: the audio thread is done with it once it is.
		if (ready) {
			ma_node_uninit(&base, nullptr);
		}
		if (binaural) {
			iplBinauralEffectRelease(&binaural);
		}
		if (direct) {
			iplDirectEffectRelease(&direct);
		}
	}

	void AudioSystem::Ear::release() {
		taken = false;
		ma_node_set_state(&base, ma_node_state_stopped);
	}

	void AudioSystem::Ear::process(ma_node* node, const float** in, ma_uint32*, float** out, ma_uint32* frameCountOut) {
		auto* ear = static_cast<Ear*>(node);
		if (ear->fresh.exchange(false)) {
			iplBinauralEffectReset(ear->binaural);
			iplDirectEffectReset(ear->direct);
		}
		IPLDirectEffectParams dulling{};
		dulling.flags = IPL_DIRECTEFFECTFLAGS_APPLYAIRABSORPTION;
		for (int band = 0; band < IPL_NUM_BANDS; ++band) {
			dulling.airAbsorption[band] = ear->air[band].load();
		}
		IPLBinauralEffectParams hearing{};
		hearing.direction = IPLVector3{ ear->x.load(), ear->y.load(), ear->z.load() };
		hearing.interpolation = IPL_HRTFINTERPOLATION_BILINEAR;
		hearing.spatialBlend = 1.f;
		hearing.hrtf = ear->hrtf;
		const float toReverb = ear->send.load();

		const auto block = static_cast<ma_uint32>(ear->mono.size());
		float* mono = ear->mono.data();
		float* sides[2] = { ear->left.data(), ear->right.data() };
		IPLAudioBuffer monoBuffer{ 1, static_cast<IPLint32>(block), &mono };
		IPLAudioBuffer stereoBuffer{ 2, static_cast<IPLint32>(block), sides };
		for (ma_uint32 done = 0; done < *frameCountOut; done += block) {
			const ma_uint32 count = (std::min)(block, *frameCountOut - done);
			const float* from = in[0] + done * 2;
			for (ma_uint32 i = 0; i < count; ++i) {
				mono[i] = 0.5f * (from[2 * i] + from[2 * i + 1]);
			}
			// Steam Audio takes whole blocks. The graph runs in blocks of this size, so a short one never comes.
			std::fill(mono + count, mono + block, 0.f);
			iplDirectEffectApply(ear->direct, &dulling, &monoBuffer, &monoBuffer);
			iplBinauralEffectApply(ear->binaural, &hearing, &monoBuffer, &stereoBuffer);
			float* dry = out[0] + done * 2;
			float* wet = out[1] + done * 2;
			for (ma_uint32 i = 0; i < count; ++i) {
				dry[2 * i] = sides[0][i];
				dry[2 * i + 1] = sides[1][i];
				wet[2 * i] = mono[i] * toReverb;
				wet[2 * i + 1] = mono[i] * toReverb;
			}
		}
	}

	// Steam Audio's part of the mix: its context and the HRTF, the ears, made up front so that a sound that starts makes
	// nothing, and the reverb they all send to. Only with a device to play to.
	struct AudioSystem::Spatial {
		IPLContext context = nullptr;
		IPLHRTF hrtf = nullptr;
		IPLAirAbsorptionModel airModel{};
		std::unique_ptr<ma_reverb_node> reverb;
		bool reverbReady = false;
		std::vector<std::unique_ptr<Ear>> ears;

		static std::unique_ptr<Spatial, SpatialDeleter> start(ma_engine* engine);
		~Spatial();
		Ear* take();
	};

	void AudioSystem::SpatialDeleter::operator()(Spatial* spatial) const {
		delete spatial;
	}

	std::unique_ptr<AudioSystem::Spatial, AudioSystem::SpatialDeleter> AudioSystem::Spatial::start(ma_engine* engine) {
		auto* graph = ma_engine_get_node_graph(engine);
		auto* endpoint = ma_engine_get_endpoint(engine);
		const ma_uint32 channels = ma_engine_get_channels(engine);
		const ma_uint32 sampleRate = ma_engine_get_sample_rate(engine);
		const ma_uint32 block = ma_node_graph_get_processing_size_in_frames(graph);
		// The HRTF is for two ears: a device of more channels keeps miniaudio's panning across its speakers.
		if (channels != 2 || block == 0) {
			LogsModule::Logger::LOG_WARNING("AudioSystem: %u channels in blocks of %u frames, so no HRTF: sounds are panned", channels, block);
			return {};
		}
		std::unique_ptr<Spatial, SpatialDeleter> spatial(new Spatial);
		IPLContextSettings contextSettings{};
		contextSettings.version = STEAMAUDIO_VERSION;
		// No further than AVX2: AVX-512 can slow the whole processor down.
		contextSettings.simdLevel = IPL_SIMDLEVEL_AVX2;
		IPLAudioSettings audio{ static_cast<IPLint32>(sampleRate), static_cast<IPLint32>(block) };
		IPLHRTFSettings hrtfSettings{};
		hrtfSettings.type = IPL_HRTFTYPE_DEFAULT;
		hrtfSettings.volume = 1.f;
		hrtfSettings.normType = IPL_HRTFNORMTYPE_NONE;
		if (iplContextCreate(&contextSettings, &spatial->context) != IPL_STATUS_SUCCESS
			|| iplHRTFCreate(spatial->context, &audio, &hrtfSettings, &spatial->hrtf) != IPL_STATUS_SUCCESS) {
			LogsModule::Logger::LOG_WARNING("AudioSystem: Steam Audio did not start, sounds are panned");
			return {};
		}
		spatial->airModel.type = IPL_AIRABSORPTIONTYPE_DEFAULT;

		// Wet alone, and silent until the settings are first read: its output volume is the wet level, an atomic the
		// main thread may set whenever.
		spatial->reverb = std::make_unique<ma_reverb_node>();
		const ma_reverb_node_config reverbConfig = ma_reverb_node_config_init(2, sampleRate);
		if (ma_reverb_node_init(graph, &reverbConfig, nullptr, spatial->reverb.get()) == MA_SUCCESS) {
			// Before it is on the graph: verblib's parameters are not for changing under the audio thread.
			verblib_set_room_size(&spatial->reverb->reverb, kRoomSize);
			verblib_set_damping(&spatial->reverb->reverb, kDamping);
			ma_node_set_output_bus_volume(spatial->reverb.get(), 0, 0.f);
			ma_node_attach_output_bus(spatial->reverb.get(), 0, endpoint, 0);
			spatial->reverbReady = true;
		}
		else {
			LogsModule::Logger::LOG_WARNING("AudioSystem: no reverb at %u Hz", sampleRate);
		}

		// The sound's two channels in; out, what the two ears hear, and the dry sound for the reverb.
		static const ma_node_vtable vtable = { &Ear::process, nullptr, 1, 2, 0 };
		const ma_uint32 inputChannels[] = { 2 };
		const ma_uint32 outputChannels[] = { 2, 2 };
		ma_node_config nodeConfig = ma_node_config_init();
		nodeConfig.vtable = &vtable;
		nodeConfig.initialState = ma_node_state_stopped;
		nodeConfig.pInputChannels = inputChannels;
		nodeConfig.pOutputChannels = outputChannels;
		IPLBinauralEffectSettings binauralSettings{ spatial->hrtf };
		IPLDirectEffectSettings directSettings{ 1 };
		for (size_t i = 0; i < kEars; ++i) {
			auto ear = std::make_unique<Ear>();
			ear->hrtf = spatial->hrtf;
			ear->mono.assign(block, 0.f);
			ear->left.assign(block, 0.f);
			ear->right.assign(block, 0.f);
			if (iplBinauralEffectCreate(spatial->context, &audio, &binauralSettings, &ear->binaural) != IPL_STATUS_SUCCESS
				|| iplDirectEffectCreate(spatial->context, &audio, &directSettings, &ear->direct) != IPL_STATUS_SUCCESS
				|| ma_node_init(graph, &nodeConfig, nullptr, &ear->base) != MA_SUCCESS) {
				break;
			}
			ear->ready = true;
			ma_node_attach_output_bus(&ear->base, 0, endpoint, 0);
			if (spatial->reverbReady) {
				ma_node_attach_output_bus(&ear->base, 1, spatial->reverb.get(), 0);
			}
			spatial->ears.push_back(std::move(ear));
		}
		if (spatial->ears.empty()) {
			LogsModule::Logger::LOG_WARNING("AudioSystem: no Steam Audio effects, sounds are panned");
			return {};
		}
		return spatial;
	}

	AudioSystem::Spatial::~Spatial() {
		// The ears off the graph before the reverb they feed, and both before the HRTF and the context they were made with.
		ears.clear();
		if (reverbReady) {
			ma_reverb_node_uninit(reverb.get(), nullptr);
		}
		if (hrtf) {
			iplHRTFRelease(&hrtf);
		}
		if (context) {
			iplContextRelease(&context);
		}
	}

	AudioSystem::Ear* AudioSystem::Spatial::take() {
		for (auto& ear : ears) {
			if (!ear->taken) {
				ear->taken = true;
				return ear.get();
			}
		}
		return nullptr;
	}

	// What comes into a room from outside it (AudioSystem::Enclosure), both channels: a low-pass of one pole, 6 dB an
	// octave, at the corner the walls' weight sets (the mass law), then the room's three lowest notes, each a peak. Off
	// the graph's way while the listener is in the open: nothing is sent through it then.
	struct AudioSystem::Walls {
		ma_lpf_node through{};
		std::array<ma_peak_node, 3> notes{};
		int made = 0; // how many of its nodes were made: 1 the low-pass, then each note
		ma_uint32 channels = 2;
		ma_uint32 sampleRate = 48000;
		float corner = 0.f;
		Math::Vec3 at{};
		float ring = 0.f;
		float width = 0.f;

		static Walls* make(ma_engine* engine);
		// As loud and as dull as walls of the corner `corner` Hz and a room ringing at `at`, each `ring` dB, `width` the Q.
		void set(float corner, const Math::Vec3& at, float ring, float width);
		ma_node* in() { return &through; }
	};

	AudioSystem::Walls* AudioSystem::Walls::make(ma_engine* engine) {
		auto walls = std::make_unique<Walls>();
		auto* graph = ma_engine_get_node_graph(engine);
		walls->channels = ma_engine_get_channels(engine);
		walls->sampleRate = ma_engine_get_sample_rate(engine);
		walls->corner = 0.45f * static_cast<float>(walls->sampleRate);
		const auto through = ma_lpf_node_config_init(walls->channels, walls->sampleRate, walls->corner, 1);
		if (ma_lpf_node_init(graph, &through, nullptr, &walls->through) != MA_SUCCESS) {
			return nullptr;
		}
		walls->made = 1;
		ma_node* last = &walls->through;
		for (size_t i = 0; i < walls->notes.size(); ++i) {
			walls->at[i] = 100.f;
			const auto note = ma_peak_node_config_init(walls->channels, walls->sampleRate, 0.0, 1.0, walls->at[i]);
			if (ma_peak_node_init(graph, &note, nullptr, &walls->notes[i]) != MA_SUCCESS) {
				// What was made off the graph again.
				WallsDeleter{}(walls.release());
				return nullptr;
			}
			walls->made = static_cast<int>(i) + 2;
			ma_node_attach_output_bus(last, 0, &walls->notes[i], 0);
			last = &walls->notes[i];
		}
		ma_node_attach_output_bus(last, 0, ma_engine_get_endpoint(engine), 0);
		return walls.release();
	}

	void AudioSystem::Walls::set(const float to, const Math::Vec3& notesAt, const float ringBy, const float widthOf) {
		const float top = 0.45f * static_cast<float>(sampleRate);
		const float wanted = std::clamp(to, 20.f, top);
		// Refiltered only for a change that can be heard.
		if (std::abs(wanted - corner) > corner * 0.02f) {
			corner = wanted;
			const auto config = ma_lpf_config_init(ma_format_f32, channels, sampleRate, corner, 1);
			ma_lpf_node_reinit(&config, &through);
		}
		const bool ringChanged = std::abs(ringBy - ring) > 0.05f || std::abs(widthOf - width) > 0.01f;
		ring = ringBy;
		width = widthOf;
		for (size_t i = 0; i < notes.size(); ++i) {
			// A note under hearing or over the top is not rung.
			const bool heard = notesAt[i] >= 20.f && notesAt[i] <= top;
			const float note = heard ? notesAt[i] : at[i];
			if (!ringChanged && std::abs(note - at[i]) <= at[i] * 0.02f) {
				continue;
			}
			at[i] = note;
			const auto config = ma_peak2_config_init(ma_format_f32, channels, sampleRate, heard ? ring : 0.0, width, at[i]);
			ma_peak_node_reinit(&config, &notes[i]);
		}
	}

	void AudioSystem::WallsDeleter::operator()(Walls* walls) const {
		// From where the sounds come in: nothing flows into a node once the one before it is off the graph.
		if (walls->made > 0) {
			ma_lpf_node_uninit(&walls->through, nullptr);
		}
		for (int i = 0; i < walls->made - 1; ++i) {
			ma_peak_node_uninit(&walls->notes[static_cast<size_t>(i)], nullptr);
		}
		delete walls;
	}

	AudioSystem::AudioSystem() : mEngine(new ma_engine) {
		// Numbers to tune (Params), read every frame.
		Params::bind("Audio", "hrtf", settings.hrtf, { .help = "Sounds heard through the HRTF, from where each is: 1 on, 0 "
			"off (panned, and without the reverb and the air absorption, which come on the same path).", .min = 0.f, .max = 1.f });
		Params::bind("Audio", "reverb wet", settings.reverb, { .help = "How loud the reverb is under the sounds it follows. "
			"A voice started without it (VoiceParams::reverb off: music, the UI) has none." });
		Params::bind("Audio", "air absorption", settings.airAbsorption, { .help = "Far sounds duller, the air taking their "
			"highs first: 1 on, 0 off.", .min = 0.f, .max = 1.f });

		// Every sound decoded whole is kept (a bird's song, a recording cut into steps): 16-bit at the file's own rate
		// and channels, half the memory or less of the engine's own float at the device's rate, and turned into that
		// as it plays.
		auto resources = ma_resource_manager_config_init();
		resources.decodedFormat = ma_format_s16;
		resources.decodedChannels = 0;
		resources.decodedSampleRate = 0;
		auto* manager = new ma_resource_manager;
		if (ma_resource_manager_init(&resources, manager) == MA_SUCCESS) {
			mResources.reset(manager);
		}
		else {
			delete manager;
		}
		ma_engine_config config = ma_engine_config_init();
		config.pResourceManager = mResources.get();
		config.periodSizeInFrames = kBlock;
		config.onProcess = mixed;
		config.pProcessUserData = mEngine.get();
		const bool silent = Render::activeGraphicsBackend() == Render::GraphicsBackend::None;
		if (!silent && ma_engine_init(&config, mEngine.get()) == MA_SUCCESS) {
			ma_engine_set_volume(mEngine.get(), heardVolume(mMasterVolume));
			mWalls.reset(Walls::make(mEngine.get()));
			mSpatial = Spatial::start(mEngine.get());
			return;
		}
		if (!silent) {
			LogsModule::Logger::LOG_WARNING("AudioSystem: no audio device, sounds are silent");
		}
		// No device: the engine still takes sounds, it is just never read.
		config.noDevice = MA_TRUE;
		config.channels = 2;
		config.sampleRate = 48000;
		if (ma_engine_init(&config, mEngine.get()) != MA_SUCCESS) {
			LogsModule::Logger::LOG_ERROR("AudioSystem: miniaudio engine failed to start");
			delete mEngine.release();
			return;
		}
		mWalls.reset(Walls::make(mEngine.get()));
	}

	// A recording being opened on a worker, and what it was opened as: nothing where it is no recording.
	struct AudioSystem::Opening {
		Tasks::Future<Data> coming;
		Data data;
		bool over = false; // taken off the worker (openings)
	};

	struct AudioSystem::Voice {
		Sound sound; // none till its recording is there (opening)
		ma_lpf_node filter{};
		bool filterReady = false;
		float cutoff = 0.f; // the filter's now
		ma_uint32 channels = 2;
		ma_uint32 sampleRate = 48000;
		// What it is heard through, if anything, and how it was last asked to be heard: silent till it is.
		Ear* ear = nullptr;
		bool walled = false; // heard through the walls now
		VoiceParams asked{ .volume = 0.f, .cutoff = kAllHighs };
		bool loop = false;
		// What stands between it and the listener: as last found, and as heard now (eased to it); when it is looked at
		// next (AudioSystem::mClock), and whether it has been since it came into the world.
		float obstacles = 0.f;
		float heardObstacles = 0.f;
		double lookAt = 0.0;
		bool looked = false;
		// Played once and let go of (a one-shot): taken away as it ends.
		bool loose = false;
		// Not begun yet: its recording, by its file, is still being opened. A stream's is its own, any other it shares.
		std::shared_ptr<Opening> opening;
		std::string file;
		bool stream = false;
		Part part;

		// The last node of its own chain: what goes on to the device or to an ear.
		ma_node* out() {
			return filterReady ? static_cast<ma_node*>(&filter) : static_cast<ma_node*>(sound.get());
		}
	};

	void AudioSystem::VoiceDeleter::operator()(Voice* voice) const {
		SFE_PROFILE_ZONE("Sound let go");
		// The sound first: it feeds the filter, and the filter the ear.
		voice->sound.reset();
		if (voice->filterReady) {
			ma_lpf_node_uninit(&voice->filter, nullptr);
		}
		if (voice->ear) {
			voice->ear->release();
		}
		delete voice;
	}

	AudioSystem::~AudioSystem() {
		// The settings go with this system; the registry keeps their values until another binds them.
		Params::unbind(&settings, &settings + 1);
		// Before the engine they are attached to; and what the workers still open, which is the resources' own.
		mVoices.clear();
		mResident.clear();
		for (const auto& opening : mOpenings) {
			opening->coming.get();
		}
		mOpenings.clear();
	}

	uint32_t AudioSystem::startVoice(std::string_view path, bool loop, bool stream, const float at) {
		// Wrapped into the recording: 1 is its start again, as a loop comes round to it.
		return addVoice(path, stream, loop, { .at = at - std::floor(at) });
	}

	float AudioSystem::voiceAt(const uint32_t id) const {
		const auto it = mVoices.find(id);
		if (it == mVoices.end()) {
			return 0.f;
		}
		if (!it->second->sound) {
			return it->second->part.at;
		}
		ma_uint64 cursor = 0;
		ma_uint64 length = 0;
		auto* sound = it->second->sound.get();
		if (ma_sound_get_length_in_pcm_frames(sound, &length) != MA_SUCCESS || length == 0 || ma_sound_get_cursor_in_pcm_frames(sound, &cursor) != MA_SUCCESS) {
			return 0.f;
		}
		return static_cast<float>(static_cast<double>(cursor % length) / static_cast<double>(length));
	}

	uint32_t AudioSystem::startSlice(std::string_view path, const float start, const float length, const float pitch) {
		return addVoice(path, false, false, { .start = start, .length = length, .pitch = pitch });
	}

	uint32_t AudioSystem::addVoice(const std::string_view path, const bool stream, const bool loop, const Part& part) {
		auto opening = opened(path, stream);
		if (!opening) {
			return 0;
		}
		std::unique_ptr<Voice, VoiceDeleter> voice(new Voice);
		voice->opening = std::move(opening);
		voice->file = FileSystem::resolve(path).string();
		voice->stream = stream;
		voice->loop = loop;
		voice->part = part;
		voice->asked.pitch = part.pitch;
		if (voice->opening->over) {
			begin(*voice);
		}
		const uint32_t id = mNextVoice++;
		mVoices.emplace(id, std::move(voice));
		return id;
	}

	bool AudioSystem::ended(const Voice& voice) {
		if (!voice.sound) {
			return !voice.opening; // what it was to play is no recording
		}
		// A slice is stopped at its end, never reaching the recording's.
		return ma_sound_at_end(voice.sound.get()) || !ma_sound_is_playing(voice.sound.get());
	}

	void AudioSystem::begin(Voice& voice) {
		SFE_PROFILE_ZONE("Sound begun");
		const auto opening = std::move(voice.opening);
		voice.opening.reset();
		// A stream reads its file by itself; what is decoded is there by now, and shared with nothing waited for.
		auto data = voice.stream || !opening->data ? std::move(opening->data) : open(voice.file, MA_RESOURCE_MANAGER_DATA_SOURCE_FLAG_DECODE);
		if (!data) {
			if (voice.stream) {
				mNoStream.insert(voice.file); // not opened again and again
			}
			return;
		}
		auto made = std::make_unique<ma_sound>();
		if (const auto result = ma_sound_init_from_data_source(mEngine.get(), data.get(), data->flags, nullptr, made.get()); result != MA_SUCCESS) {
			LogsModule::Logger::LOG_ERROR("AudioSystem: cannot play %s (%s)", voice.file.c_str(), ma_result_description(result));
			return;
		}
		made->pResourceManagerDataSource = data.release();
		voice.sound.reset(made.release());
		auto* sound = voice.sound.get();
		voice.channels = ma_engine_get_channels(mEngine.get());
		voice.sampleRate = ma_engine_get_sample_rate(mEngine.get());
		voice.cutoff = kAllHighs;
		const auto config = ma_lpf_node_config_init(voice.channels, voice.sampleRate, voice.cutoff, 2);
		if (ma_lpf_node_init(ma_engine_get_node_graph(mEngine.get()), &config, nullptr, &voice.filter) == MA_SUCCESS) {
			voice.filterReady = true;
			ma_node_attach_output_bus(&voice.filter, 0, ma_engine_get_endpoint(mEngine.get()), 0);
			ma_node_attach_output_bus(sound, 0, &voice.filter, 0);
		}
		ma_sound_set_looping(sound, voice.loop);
		// As it has been asked to be heard while it waited, before it is: not from the world's origin at full volume.
		apply(voice);
		const auto& part = voice.part;
		if (part.length > 0.f) {
			cut(sound, part.start, part.length, voice.asked.pitch);
		}
		else if (ma_uint64 length = 0; part.at > 0.f && ma_sound_get_length_in_pcm_frames(sound, &length) == MA_SUCCESS && length > 0) {
			ma_sound_seek_to_pcm_frame(sound, (std::min)(static_cast<ma_uint64>(static_cast<double>(part.at) * static_cast<double>(length)), length - 1));
		}
		ma_sound_start(sound);
	}

	void AudioSystem::setVoice(const uint32_t id, const VoiceParams& params) {
		if (const auto it = mVoices.find(id); it != mVoices.end()) {
			set(*it->second, params);
		}
	}

	void AudioSystem::set(Voice& voice, const VoiceParams& params) {
		voice.asked = params;
		// Come into the world: what stands between it and the listener found at once, heard as it is.
		if (!params.spatial) {
			voice.obstacles = voice.heardObstacles = 0.f;
			voice.looked = false;
		}
		else if (!voice.looked) {
			voice.obstacles = voice.heardObstacles = obstaclesAt(params.pos);
			voice.lookAt = mClock + kObstacleLook;
			voice.looked = true;
		}
		apply(voice);
	}

	void AudioSystem::apply(Voice& voice) {
		if (!voice.sound) {
			return;
		}
		auto* sound = voice.sound.get();
		const auto& asked = voice.asked;
		ma_sound_set_spatialization_enabled(sound, asked.spatial);
		setPosition(sound, asked.pos);
		ma_sound_set_pitch(sound, asked.pitch);
		ma_sound_set_min_distance(sound, asked.minDistance);
		ma_sound_set_max_distance(sound, asked.maxDistance);
		heard(voice);
		route(voice);
	}

	void AudioSystem::heard(Voice& voice) {
		const auto past = obstructed(voice.asked.spatial ? voice.heardObstacles : 0.f);
		ma_sound_set_volume(voice.sound.get(), voice.asked.volume * past.gain);
		const float cutoff = (std::min)(voice.asked.cutoff, past.cutoff);
		// Refiltered only for a change that can be heard.
		if (voice.filterReady && std::abs(cutoff - voice.cutoff) > voice.cutoff * 0.05f) {
			voice.cutoff = cutoff;
			const auto config = ma_lpf_config_init(ma_format_f32, voice.channels, voice.sampleRate, cutoff, 2);
			ma_lpf_node_reinit(&config, &voice.filter);
		}
	}

	AudioSystem::Obstructed AudioSystem::obstructed(const float obstacles) {
		if (!(obstacles > 0.f)) {
			return {};
		}
		return { std::pow(kObstacleGain, obstacles), (std::max)(kAllHighs * std::pow(kObstacleHighs, obstacles), (std::min)(kObstacleLeastHighs, kAllHighs)) };
	}

	float AudioSystem::obstaclesAt(const Math::Vec3& at) const {
		if (!mEngine || mObstacles.empty()) {
			return 0.f;
		}
		SFE_PROFILE_ZONE("Sound's way looked along");
		const auto listener = ma_engine_listener_get_position(mEngine.get(), 0);
		const Math::Vec3 from{ listener.x, listener.y, listener.z };
		float count = 0.f;
		for (const auto& [owner, obstacles] : mObstacles) {
			count += (std::max)(obstacles(from, at), 0.f);
		}
		return count;
	}

	void AudioSystem::setObstacles(const void* owner, Obstacles obstacles) {
		std::erase_if(mObstacles, [owner](const auto& one) { return one.first == owner; });
		if (obstacles) {
			mObstacles.emplace_back(owner, std::move(obstacles));
		}
	}

	float AudioSystem::obstaclesOf(const uint32_t id) const {
		const auto it = mVoices.find(id);
		return it != mVoices.end() && it->second->asked.spatial ? it->second->heardObstacles : 0.f;
	}

	void AudioSystem::setEnclosure(const Enclosure& enclosure) {
		mEnclosure = enclosure;
		if (!mWalls) {
			return;
		}
		const bool closed = enclosure.walls > 0.f;
		if (closed) {
			mWalls->set(wallsCorner(enclosure.walls), modesOf(enclosure.size), kRing, kRingWidth);
		}
		// The world's reverb is outside too.
		if (mSpatial && mSpatial->reverbReady && closed != mReverbWalled) {
			mReverbWalled = closed;
			ma_node_attach_output_bus(mSpatial->reverb.get(), 0, closed ? mWalls->in() : static_cast<ma_node*>(ma_engine_get_endpoint(mEngine.get())), 0);
		}
	}

	bool AudioSystem::behindWalls(const uint32_t id) const {
		const auto it = mVoices.find(id);
		return it != mVoices.end() && (it->second->sound ? it->second->walled : behind(*it->second));
	}

	bool AudioSystem::behind(const Voice& voice) const {
		return mWalls && voice.asked.spatial && outside(mEnclosure, voice.asked.pos);
	}

	bool AudioSystem::outside(const Enclosure& enclosure, const Math::Vec3& at) {
		if (enclosure.walls <= 0.f) {
			return false;
		}
		const Math::Vec3 from = at - Math::Vec3(enclosure.frame[3]);
		for (int axis = 0; axis < 3; ++axis) {
			const Math::Vec3 way(enclosure.frame[axis]);
			const float length = Math::length(way);
			if (length > 1e-6f && std::abs(Math::dot(from, way) / length) > 0.5f * enclosure.size[static_cast<size_t>(axis)]) {
				return true;
			}
		}
		return false;
	}

	float AudioSystem::wallsCorner(const float walls) {
		// The mass law: 20 log10(f m) - 47 dB lost, nothing at f m = 10^(47/20).
		return walls > 0.f ? std::pow(10.f, 47.f / 20.f) / walls : 0.f;
	}

	Math::Vec3 AudioSystem::modesOf(const Math::Vec3& size) {
		Math::Vec3 notes{};
		for (size_t axis = 0; axis < 3; ++axis) {
			notes[axis] = size[axis] > 0.f ? kSpeedOfSound / (2.f * size[axis]) : 0.f;
		}
		return notes;
	}

	bool AudioSystem::voiceEnded(const uint32_t id) const {
		const auto it = mVoices.find(id);
		return it == mVoices.end() || ended(*it->second);
	}

	void AudioSystem::stopVoice(const uint32_t id) {
		mVoices.erase(id);
	}

	namespace {
		double keepDecoded() {
			static float& seconds = Params::value("Audio", "keepDecoded", 60.f, { .help = "Seconds a recording nothing has "
				"asked for is still kept decoded in memory; asked for later it is decoded again, off the main thread.", .min = 0.f, .max = 3600.f });
			return static_cast<double>(seconds);
		}
	}

	AudioSystem::Data AudioSystem::open(const std::string& file, const uint32_t flags) const {
		// Its data opened here, not by the sound: let go of here too (letGo). Waited for till its channels are known, which
		// the sound is made by, as the sound's own opening does.
		auto config = ma_resource_manager_data_source_config_init();
		const std::filesystem::path path(file);
#ifdef _WIN32
		config.pFilePathW = path.c_str();
#else
		config.pFilePath = path.c_str();
#endif
		config.flags = flags | MA_RESOURCE_MANAGER_DATA_SOURCE_FLAG_WAIT_INIT;
		auto data = std::make_unique<ma_resource_manager_data_source>();
		const auto result = ma_resource_manager_data_source_init_ex(mResources.get(), &config, data.get());
		if (result == MA_SUCCESS) {
			return Data(data.release());
		}
		if (!jobsOver(*data)) {
			// Not opened with a job of it still about, or never to come (no room for it): not to be waited for, and it may
			// count itself yet, so this little is left to it.
			(void)data.release();
		}
		LogsModule::Logger::LOG_ERROR("AudioSystem: cannot open %s (%s)", file.c_str(), ma_result_description(result));
		return {};
	}

	std::shared_ptr<AudioSystem::Opening> AudioSystem::opened(const std::string_view path, const bool stream) {
		if (!mEngine) {
			return nullptr;
		}
		const auto file = FileSystem::resolve(path).string();
		if (!stream) {
			// Decoded once: the resident holds the data, every sound after it only shares it.
			if (const auto found = mResident.find(file); found != mResident.end()) {
				found->second.askedAt = mClock;
				return found->second.opened->over && !found->second.opened->data ? nullptr : found->second.opened;
			}
		}
		else if (mNoStream.contains(file)) {
			return nullptr;
		}
		std::error_code error;
		if (!std::filesystem::is_regular_file(file, error)) {
			LogsModule::Logger::LOG_ERROR("AudioSystem: no recording at %s", file.c_str());
			return nullptr;
		}
		auto opening = std::make_shared<Opening>();
		opening->coming = Tasks::async([this, file, flags = static_cast<uint32_t>(stream ? MA_RESOURCE_MANAGER_DATA_SOURCE_FLAG_STREAM : MA_RESOURCE_MANAGER_DATA_SOURCE_FLAG_DECODE)] {
			return open(file, flags);
		}, Tasks::Priority::Normal, stream ? "Sound's stream opened" : "Sound decoded");
		if (!opening->coming.valid()) {
			return nullptr; // the workers stop: the end of the program
		}
		mOpenings.push_back(opening);
		if (!stream) {
			mResident.emplace(file, Resident{ opening, mClock });
		}
		return opening;
	}

	void AudioSystem::openings() {
		std::erase_if(mOpenings, [](const auto& opening) {
			if (!opening->coming.ready()) {
				return false;
			}
			opening->data = opening->coming.get();
			opening->over = true;
			return true;
		});
	}

	void AudioSystem::releaseResidents() {
		if (mClock < mResidentsLookedAt + 1.0) {
			return;
		}
		mResidentsLookedAt = mClock;
		std::erase_if(mResident, [&](const auto& one) { return mClock - one.second.askedAt > keepDecoded(); });
	}

	void AudioSystem::route(Voice& voice) {
		ma_sound* sound = voice.sound.get();
		ma_node* out = voice.out();
		Ear*& ear = voice.ear;
		bool& walled = voice.walled;
		const bool spatial = voice.asked.spatial;
		const bool reverb = voice.asked.reverb;
		const ma_vec3f pos = ma_sound_get_position(sound);
		// Where it is heard from: through the walls of the room the listener is in, when it sounds outside it.
		const bool behind = this->behind(voice);
		ma_node* heard = behind ? mWalls->in() : static_cast<ma_node*>(ma_engine_get_endpoint(mEngine.get()));
		if (!mSpatial || settings.hrtf <= 0.5f || !spatial) {
			if (ear) {
				// Back to the device, panned as before.
				ma_sound_set_directional_attenuation_factor(sound, 1.f);
				ma_node_attach_output_bus(out, 0, heard, 0);
				ear->release();
				ear = nullptr;
				walled = behind;
			}
			else if (behind != walled) {
				ma_node_attach_output_bus(out, 0, heard, 0);
				walled = behind;
			}
			return;
		}
		const bool taking = !ear;
		if (taking) {
			ear = mSpatial->take();
			// Every ear taken: panned by miniaudio until one is free, never dropped.
			if (!ear) {
				if (behind != walled) {
					ma_node_attach_output_bus(out, 0, heard, 0);
					walled = behind;
				}
				return;
			}
		}
		const ma_vec3f at = ma_engine_listener_get_position(mEngine.get(), 0);
		const ma_vec3f ahead = ma_engine_listener_get_direction(mEngine.get(), 0);
		const ma_vec3f up = ma_engine_listener_get_world_up(mEngine.get(), 0);
		const IPLVector3 source{ pos.x, pos.y, pos.z };
		const IPLVector3 listener{ at.x, at.y, at.z };
		// Right on the listener a sound has no direction: it is heard from ahead.
		IPLVector3 direction{ 0.f, 0.f, -1.f };
		if (Math::length(Math::Vec3(pos.x - at.x, pos.y - at.y, pos.z - at.z)) > 0.01f) {
			direction = iplCalculateRelativeDirection(mSpatial->context, source, listener, IPLVector3{ ahead.x, ahead.y, ahead.z }, IPLVector3{ up.x, up.y, up.z });
		}
		ear->x = direction.x;
		ear->y = direction.y;
		ear->z = direction.z;
		float air[IPL_NUM_BANDS];
		for (float& band : air) {
			band = 1.f;
		}
		if (settings.airAbsorption > 0.5f) {
			iplAirAbsorptionCalculate(mSpatial->context, source, listener, &mSpatial->airModel, air);
		}
		for (int band = 0; band < IPL_NUM_BANDS; ++band) {
			ear->air[band] = air[band];
		}
		ear->send = reverb ? 1.f : 0.f;
		// An ear another sound had may still be sent through the walls, or not.
		if (taking || behind != walled) {
			ma_node_attach_output_bus(&ear->base, 0, heard, 0);
			walled = behind;
		}
		if (taking) {
			// Aimed before it is heard. miniaudio still makes it quieter with distance, but no longer pans it.
			ear->fresh = true;
			ma_sound_set_directional_attenuation_factor(sound, 0.f);
			ma_node_attach_output_bus(out, 0, &ear->base, 0);
			ma_node_set_state(&ear->base, ma_node_state_started);
		}
	}

	void AudioSystem::update(float dt) {
		if (!mEngine) {
			return;
		}
		// Heard only while its window is shown (heardVolume); one recorded is mixed all the same, and kept off the device.
		const float shown = heardVolume(mMasterVolume);
		const bool recorded = HeardRecorder::running();
		if (recorded && shown <= 0.f) {
			reaches.store(false, std::memory_order_relaxed);
		}
		else if (!recorded) {
			// Only once the volume is down again, a block on.
			reaches.store(shown > 0.f || ma_engine_get_volume(mEngine.get()) <= 0.f, std::memory_order_relaxed);
		}
		if (const float heard = recorded ? mMasterVolume : shown; ma_engine_get_volume(mEngine.get()) != heard) {
			ma_engine_set_volume(mEngine.get(), heard);
		}
		// The world stopped (WorldStop.h): the device with it, every sound where it is, to go on from there.
		if (ma_engine_get_device(mEngine.get())) {
			if (const bool stopped = WorldStop::stopped(); stopped != mStoppedHere) {
				mStoppedHere = stopped;
				if (stopped) {
					ma_engine_stop(mEngine.get());
				}
				else {
					ma_engine_start(mEngine.get());
				}
			}
			if (mStoppedHere) {
				return;
			}
		}
		++mFrame;
		mClock += dt;
		openings();
		releaseResidents();
		updateListener();
		if (mSpatial && mSpatial->reverbReady) {
			// All the reverb gives is wet: its volume is the wet level.
			ma_node_set_output_bus_volume(mSpatial->reverb.get(), 0, (std::max)(settings.reverb, 0.f));
		}

		for (auto [entity, source, transform] : ECSHandler::registry().view<AudioSourceComponent, const TransformComponent>()) {
			auto it = mSources.find(entity);
			if (it != mSources.end() && (!source->mPlaying || it->second.path != source->mPath || it->second.stream != source->mStream)) {
				mVoices.erase(it->second.voice);
				mSources.erase(it);
				it = mSources.end();
			}
			if (!source->mPlaying) {
				continue;
			}
			if (it == mSources.end()) {
				const uint32_t voice = addVoice(source->mPath, source->mStream, source->mLoop, {});
				if (!voice) {
					source->mPlaying = false;
					continue;
				}
				it = mSources.emplace(entity, Source{ voice, source->mPath, source->mStream }).first;
			}
			else if (voiceEnded(it->second.voice)) {
				mVoices.erase(it->second.voice);
				mSources.erase(it);
				source->mPlaying = false;
				continue;
			}
			it->second.seenFrame = mFrame;
			auto& voice = *mVoices.at(it->second.voice);
			voice.loop = source->mLoop;
			if (voice.sound) {
				ma_sound_set_looping(voice.sound.get(), voice.loop);
			}
			VoiceParams params;
			params.pos = transform ? Math::Vec3(transform->getTransform()[3]) : voice.asked.pos;
			params.volume = source->mVolume;
			params.pitch = source->mPitch;
			params.spatial = source->mSpatial;
			params.minDistance = source->mMinDistance;
			params.maxDistance = source->mMaxDistance;
			// miniaudio's falloff only levels out at the far distance, it never goes quiet: the last fifth of the way
			// fades it to nothing, or a fire is heard faintly across the whole map.
			if (transform && source->mSpatial) {
				const auto listener = ma_engine_listener_get_position(mEngine.get(), 0);
				const float distance = Math::length(params.pos - Math::Vec3(listener.x, listener.y, listener.z));
				const float fade = (std::max)(0.2f * source->mMaxDistance, 0.01f);
				params.volume *= std::clamp((source->mMaxDistance - distance) / fade, 0.f, 1.f);
			}
			set(voice, params);
		}

		// Sources whose component or entity is gone.
		std::erase_if(mSources, [this](const auto& source) {
			if (source.second.seenFrame == mFrame) {
				return false;
			}
			mVoices.erase(source.second.voice);
			return true;
		});
		// Every voice: a one-shot that has ended let go of; the rest heard past what stands between them and the listener,
		// looked at again once a look, and turned to where the listener now is.
		// Those begun together come due together: no more looked at a frame than all of them over a look ask for, the rest on
		// the frames after.
		const float ease = (std::min)(dt / (std::max)(kObstacleLook, 1e-3f), 1.f);
		auto looks = 1 + static_cast<size_t>(std::ceil(static_cast<float>(mVoices.size()) * ease));
		for (auto it = mVoices.begin(); it != mVoices.end();) {
			auto& voice = *it->second;
			if (voice.opening && voice.opening->over) {
				begin(voice);
			}
			if (voice.loose && ended(voice)) {
				it = mVoices.erase(it);
				continue;
			}
			if (voice.asked.spatial && voice.looked) {
				if (looks > 0 && mClock >= voice.lookAt) {
					--looks;
					voice.obstacles = obstaclesAt(voice.asked.pos);
					voice.lookAt = mClock + kObstacleLook;
				}
				voice.heardObstacles += (voice.obstacles - voice.heardObstacles) * ease;
			}
			if (voice.sound) {
				heard(voice);
				route(voice);
			}
			++it;
		}
	}

	void AudioSystem::updateListener() {
		auto listener = ecss::INVALID_ID;
		for (auto [entity, tag, transform] : ECSHandler::registry().view<const AudioListenerComponent, const TransformComponent>()) {
			if (transform) {
				listener = entity;
				break;
			}
		}
		if (listener == ecss::INVALID_ID) {
			if (const auto camera = ECSHandler::systemManager().getSystem<CameraSystem>()) {
				listener = camera->getCurrentCamera();
			}
		}

		if (listener == ecss::INVALID_ID) {
			return;
		}
		const auto transform = ECSHandler::registry().pinComponent<const TransformComponent>(listener);
		if (!transform) {
			return;
		}
		const auto m = transform->getTransform();
		const Math::Vec3 forward = Math::normalize(-Math::Vec3(m[2]));
		const Math::Vec3 up = Math::normalize(Math::Vec3(m[1]));
		ma_engine_listener_set_position(mEngine.get(), 0, m[3][0], m[3][1], m[3][2]);
		ma_engine_listener_set_direction(mEngine.get(), 0, forward.x, forward.y, forward.z);
		ma_engine_listener_set_world_up(mEngine.get(), 0, up.x, up.y, up.z);
	}

	void AudioSystem::startOneShot(const std::string_view path, const Math::Vec3& pos, const float volume, const Part& part) {
		const uint32_t id = addVoice(path, false, false, part);
		if (!id) {
			return;
		}
		auto& voice = *mVoices.at(id);
		voice.loose = true;
		VoiceParams params;
		params.pos = pos;
		params.volume = volume;
		params.pitch = part.pitch;
		// As far as miniaudio hears a sound by itself (its own defaults): quieter the further off, to any distance.
		params.minDistance = 1.f;
		params.maxDistance = std::numeric_limits<float>::max();
		set(voice, params);
	}

	void AudioSystem::playOneShot(std::string_view path, const Math::Vec3& pos, float volume) {
		startOneShot(path, pos, volume, {});
	}

	void AudioSystem::playSlice(std::string_view path, const float start, const float length, const Math::Vec3& pos, const float volume, const float pitch) {
		startOneShot(path, pos, volume, { .start = start, .length = length, .pitch = pitch });
	}

	void AudioSystem::cut(ma_sound* sound, const float start, const float length, const float pitch) {
		ma_uint32 sampleRate = 0;
		ma_sound_get_data_format(sound, nullptr, nullptr, &sampleRate, nullptr, 0);
		ma_sound_seek_to_pcm_frame(sound, static_cast<ma_uint64>(start * static_cast<float>(sampleRate)));
		ma_sound_set_pitch(sound, pitch);
		ma_sound_set_fade_in_milliseconds(sound, 0.f, 1.f, 4);
		const auto now = ma_engine_get_time_in_milliseconds(mEngine.get());
		ma_sound_set_stop_time_with_fade_in_milliseconds(sound, now + static_cast<ma_uint64>(length * 1000.f / (std::max)(pitch, 0.1f)), 40);
	}

	namespace {
		// A recording's loudness in windows of about 12 ms (kLoudnessWindow seconds each), and its usual level (the
		// median window) and its loud one (louder than all but 2%). Empty when it cannot be decoded.
		constexpr ma_uint32 kLoudnessRate = 22050;
		constexpr size_t kLoudnessFrames = 256;
		constexpr float kLoudnessWindow = static_cast<float>(kLoudnessFrames) / kLoudnessRate;
		std::vector<float> loudnessOf(std::string_view path, float& quiet, float& loud) {
			std::vector<float> energy;
			ma_decoder_config config = ma_decoder_config_init(ma_format_f32, 1, kLoudnessRate);
			ma_uint64 frames = 0;
			void* data = nullptr;
			const auto file = FileSystem::resolve(path).string();
			if (ma_decode_file(file.c_str(), &config, &frames, &data) != MA_SUCCESS || !data) {
				LogsModule::Logger::LOG_ERROR("AudioSystem: cannot decode %s", file.c_str());
				return energy;
			}
			const auto* samples = static_cast<float*>(data);
			energy.resize(static_cast<size_t>(frames) / kLoudnessFrames);
			for (size_t w = 0; w < energy.size(); ++w) {
				float sum = 0.f;
				for (size_t i = 0; i < kLoudnessFrames; ++i) {
					const float s = samples[w * kLoudnessFrames + i];
					sum += s * s;
				}
				energy[w] = std::sqrt(sum / kLoudnessFrames);
			}
			ma_free(data, nullptr);
			if (!energy.empty()) {
				std::vector<float> sorted = energy;
				std::sort(sorted.begin(), sorted.end());
				quiet = sorted[sorted.size() / 2];
				loud = sorted[sorted.size() * 98 / 100];
			}
			return energy;
		}

		// Of the loudest of a piece: what is under kSilence of it (30 dB) is silence, and a stretch that never gets to
		// kFaint of it (20 dB) is no more than the noise a recording may open on.
		constexpr float kSilence = 0.03f;
		constexpr float kFaint = 0.1f;

		// What is heard of a recording, whatever its usual level: over a twentieth of its loud one (26 dB under it) and well
		// over its own noise, the level a tenth of its windows are under. And how many windows under that do not end it.
		float heardFrom(const std::vector<float>& energy, const float loud) {
			std::vector<float> sorted = energy;
			const auto tenth = sorted.begin() + static_cast<std::ptrdiff_t>(sorted.size() / 10);
			std::nth_element(sorted.begin(), tenth, sorted.end());
			return sorted.empty() ? 0.f : (std::max)(loud * 0.05f, *tenth * 1.5f);
		}
		constexpr int kHeardOver = 5;

		// Where the sound of windows [begin, end) starts: at the first stretch, unbroken by a silence of `gapWindows`,
		// that gets anywhere near the loudest of them. The loudness a recording is cut by cannot tell: a click is under
		// 2% of its windows, so the loud level misses it and silence passes for sound.
		int soundStart(const std::vector<float>& energy, const int begin, const int end, const int gapWindows) {
			const float top = *std::max_element(energy.begin() + begin, energy.begin() + end);
			int first = -1;
			int silent = gapWindows;
			for (int w = begin; w < end; ++w) {
				if (energy[w] < top * kSilence) {
					if (++silent >= gapWindows) {
						first = -1;
					}
					continue;
				}
				if (first < 0) {
					first = w;
				}
				silent = 0;
				if (energy[w] >= top * kFaint) {
					return first;
				}
			}
			return begin;
		}
	}

	std::vector<std::pair<float, float>> AudioSystem::findCalls(std::string_view path, const float gap, const float maxLength) {
		std::vector<std::pair<float, float>> calls;
		float quiet = 0.f;
		float loud = 0.f;
		const auto energy = loudnessOf(path, quiet, loud);
		// Sound is anything a little over the usual level; a call is sound broken by no silence of `gap` or longer, with
		// something in it well over that level, as a hit has (findHits).
		const float sound = quiet + (loud - quiet) * 0.12f;
		const float strong = quiet + (loud - quiet) * 0.35f;
		const int gapWindows = (std::max)(1, static_cast<int>(gap / kLoudnessWindow));
		const int reach = static_cast<int>(maxLength / kLoudnessWindow) + 1;
		const int n = static_cast<int>(energy.size());
		std::vector<std::pair<int, int>> spans;
		for (int w = 0; w < n;) {
			if (energy[w] < sound) {
				++w;
				continue;
			}
			const int begin = w;
			int last = w;
			float peak = energy[w];
			for (int silent = 0; ++w < n;) {
				if (energy[w] >= sound) {
					last = w;
					silent = 0;
					peak = (std::max)(peak, energy[w]);
				}
				else if (++silent >= gapWindows) {
					break;
				}
			}
			if (peak >= strong && static_cast<float>(last - begin + 1) * kLoudnessWindow >= 0.06f) {
				spans.emplace_back(begin, last);
			}
		}
		// Where the usual level is the sound's own (a recording that sounds over half its length), what is quieter in it is
		// under `sound` and still heard: each call goes on both ways while that lasts, up to the next one.
		const float heard = (std::min)(sound, heardFrom(energy, loud));
		for (size_t i = 0; i < spans.size(); ++i) {
			auto& [begin, last] = spans[i];
			const int from = i > 0 ? spans[i - 1].second + 1 : 0;
			const int to = i + 1 < spans.size() ? spans[i + 1].first : n;
			for (int w = last + 1; w < to && w - last <= kHeardOver; ++w) {
				last = energy[w] >= heard ? w : last;
			}
			for (int w = begin - 1; w >= from && begin - w <= kHeardOver; --w) {
				begin = energy[w] >= heard ? w : begin;
			}
			// From just before its sound starts (judged by what will be played of it, at most `maxLength`) to a short tail
			// after it last sounded.
			const int first = soundStart(energy, begin, (std::min)(last + 1, begin + reach), gapWindows);
			const float start = (std::max)(0.f, static_cast<float>(first - 2) * kLoudnessWindow);
			const float end = static_cast<float>(last + 1) * kLoudnessWindow + (std::min)(gap * 0.5f, 0.15f);
			calls.emplace_back(start, (std::min)(end - start, maxLength));
		}
		// Nothing in it stands out as a call (one short click, one sound loud all through): it is one sound, from where
		// it starts; a piece past the recording's end stops at the end.
		if (calls.empty() && n > 0) {
			calls.emplace_back((std::max)(0.f, static_cast<float>(soundStart(energy, 0, n, gapWindows) - 2) * kLoudnessWindow), maxLength);
		}
		return calls;
	}

	std::vector<std::pair<float, float>> AudioSystem::findHits(std::string_view path, const float maxLength) {
		std::vector<std::pair<float, float>> hits;
		float quiet = 0.f;
		float loud = 0.f;
		const auto energy = loudnessOf(path, quiet, loud);
		if (energy.empty()) {
			return hits;
		}
		const float threshold = quiet + (loud - quiet) * 0.35f;
		const float windowSeconds = kLoudnessWindow;
		// A hit is the loudest window for a fifth of a second either way, well over the recording's usual level; it
		// starts where the loudness first rose towards it.
		constexpr int kReach = 18;
		std::vector<float> starts;
		for (int w = 0; w < static_cast<int>(energy.size()); ++w) {
			if (energy[w] < threshold) {
				continue;
			}
			bool peak = true;
			for (int k = (std::max)(0, w - kReach); k < (std::min)(static_cast<int>(energy.size()), w + kReach + 1) && peak; ++k) {
				peak = energy[k] < energy[w] || (energy[k] == energy[w] && k >= w);
			}
			if (!peak) {
				continue;
			}
			int begin = w;
			while (begin > 0 && w - begin < 10 && energy[begin - 1] > energy[w] * 0.25f) {
				--begin;
			}
			starts.push_back((std::max)(0.f, (static_cast<float>(begin) - 1.f) * windowSeconds));
		}
		for (size_t i = 0; i < starts.size(); ++i) {
			const float next = i + 1 < starts.size() ? starts[i + 1] : starts[i] + maxLength;
			const float length = (std::min)(next - starts[i] - 0.02f, maxLength);
			if (length > 0.1f) {
				hits.emplace_back(starts[i], length);
			}
		}
		return hits;
	}

	bool AudioSystem::isPlaying(ecss::EntityId entity) const {
		const auto it = mSources.find(entity);
		if (it == mSources.end()) {
			return false;
		}
		const auto voice = mVoices.find(it->second.voice);
		return voice != mVoices.end() && !ended(*voice->second);
	}

	void AudioSystem::setMasterVolume(float volume) {
		mMasterVolume = volume;
		if (mEngine) {
			ma_engine_set_volume(mEngine.get(), heardVolume(volume));
		}
	}
}

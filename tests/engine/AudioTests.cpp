#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <json/value.h>

#include "EngineTestFixture.h"
#include "componentsModule/AudioSourceComponent.h"
#include "componentsModule/TransformComponent.h"
#include "ecss/Registry.h"
#include "systemsModule/HeardRecorder.h"
#include "systemsModule/systems/AudioSystem.h"

namespace SFE::EngineTests {
	using ComponentsModule::TransformComponent;

	namespace {
		// A second of silence: 16-bit mono PCM. Written once: a worker may be reading it still for the test before.
		std::filesystem::path writeWav(const uint32_t seconds = 1) {
			constexpr uint32_t kRate = 48000;
			const uint32_t kDataSize = kRate * 2 * seconds;
			const auto path = std::filesystem::temp_directory_path() / (seconds == 1 ? "sfe_audio_test.wav" : "sfe_audio_long_test.wav");
			static std::set<uint32_t> written;
			if (!written.insert(seconds).second) {
				return path;
			}
			std::ofstream out(path, std::ios::binary);
			const auto u32 = [&](uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
			const auto u16 = [&](uint16_t v) { out.write(reinterpret_cast<const char*>(&v), 2); };
			out.write("RIFF", 4); u32(36 + kDataSize); out.write("WAVE", 4);
			out.write("fmt ", 4); u32(16); u16(1); u16(1); u32(kRate); u32(kRate * 2); u16(2); u16(16);
			out.write("data", 4); u32(kDataSize);
			out.write(std::string(kDataSize, '\0').data(), kDataSize);
			return path;
		}

		SystemsModule::AudioSystem* audio() {
			return ECSHandler::systemManager().getSystem<SystemsModule::AudioSystem>();
		}
	}

	// A source plays while its flag is set, and stops when the flag is cleared or the component goes away.
	TEST(AudioTest, SourceFollowsItsComponent) {
		ASSERT_TRUE(audio());
		const auto wav = writeWav();
		auto& registry = ECSHandler::registry();
		const auto id = registry.takeEntity();
		registry.addComponent<TransformComponent>(id, id);
		auto* source = registry.addComponent<AudioSourceComponent>(id);
		source->mPath = wav.string();
		source->mPlaying = true;

		step();
		EXPECT_TRUE(audio()->isPlaying(id));

		registry.pinComponent<AudioSourceComponent>(id)->mPlaying = false;
		step();
		EXPECT_FALSE(audio()->isPlaying(id));

		registry.pinComponent<AudioSourceComponent>(id)->mPlaying = true;
		step();
		EXPECT_TRUE(audio()->isPlaying(id));

		ECSHandler::destroyEntity(id);
		step();
		EXPECT_FALSE(audio()->isPlaying(id));
	}

	// A file that cannot be opened clears the flag instead of retrying every frame.
	TEST(AudioTest, MissingFileStopsTheSource) {
		ASSERT_TRUE(audio());
		auto& registry = ECSHandler::registry();
		const auto id = registry.takeEntity();
		auto* source = registry.addComponent<AudioSourceComponent>(id);
		source->mPath = "sounds/does_not_exist.wav";
		source->mPlaying = true;

		step();
		EXPECT_FALSE(audio()->isPlaying(id));
		EXPECT_FALSE(registry.pinComponent<const AudioSourceComponent>(id)->mPlaying);
		ECSHandler::destroyEntity(id);
	}

	namespace {
		// A recording made up piece by piece: 16-bit mono PCM at 48 kHz, as what findCalls is given.
		class Recording {
		public:
			// `seconds` of a 1 kHz tone this loud (1: full scale); 0: silence.
			Recording& tone(const float seconds, const float level) {
				const auto count = static_cast<size_t>(seconds * kRate);
				for (size_t i = 0; i < count; ++i) {
					mSamples.push_back(static_cast<int16_t>(level * 32767.f * std::sin(6.2831855f * 1000.f * static_cast<float>(i) / kRate)));
				}
				return *this;
			}

			std::string write(const std::string& name) const {
				const auto path = std::filesystem::temp_directory_path() / ("sfe_cut_" + name + ".wav");
				const auto dataSize = static_cast<uint32_t>(mSamples.size() * 2);
				std::ofstream out(path, std::ios::binary);
				const auto u32 = [&](uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
				const auto u16 = [&](uint16_t v) { out.write(reinterpret_cast<const char*>(&v), 2); };
				out.write("RIFF", 4); u32(36 + dataSize); out.write("WAVE", 4);
				out.write("fmt ", 4); u32(16); u16(1); u16(1); u32(kRate); u32(kRate * 2); u16(2); u16(16);
				out.write("data", 4); u32(dataSize);
				out.write(reinterpret_cast<const char*>(mSamples.data()), dataSize);
				return path.string();
			}

		private:
			static constexpr uint32_t kRate = 48000;
			std::vector<int16_t> mSamples;
		};

		constexpr float kGap = 0.25f;
		constexpr float kLongest = 4.f;
		constexpr float kNear = 0.03f;
		// A piece starts this long before its sound: two windows of the loudness it is cut by.
		constexpr float kMargin = 2.f * 256.f / 22050.f;
	}

	// One click in a long silence is under 2% of the recording, so the level it is cut by never saw it. A play of it
	// starts at the click, not a second of silence before.
	TEST(AudioCuts, ALoneClickStartsAtTheClick) {
		ASSERT_TRUE(audio());
		const auto calls = audio()->findCalls(Recording().tone(1.f, 0.f).tone(0.008f, 0.7f).tone(1.f, 0.f).write("click"), kGap, kLongest);
		ASSERT_EQ(calls.size(), 1u);
		EXPECT_NEAR(calls[0].first, 1.f - kMargin, kNear);
	}

	// A breath of noise at the head of the file, then a wait, then the sound: the wait is not played.
	TEST(AudioCuts, TheNoiseARecordingOpensOnIsNotItsSound) {
		ASSERT_TRUE(audio());
		const auto calls = audio()->findCalls(Recording().tone(0.06f, 0.05f).tone(0.8f, 0.001f).tone(0.02f, 0.7f).tone(0.1f, 0.f).write("noise_head"), kGap, kLongest);
		ASSERT_EQ(calls.size(), 1u);
		EXPECT_NEAR(calls[0].first, 0.86f - kMargin, kNear);
	}

	// Nothing long enough to be a call: the recording is one sound, played from where it starts, and to its end.
	TEST(AudioCuts, ARecordingWithNoCallIsPlayedFromItsFirstSound) {
		ASSERT_TRUE(audio());
		const auto calls = audio()->findCalls(Recording().tone(0.035f, 0.05f).tone(0.8f, 0.f).tone(0.01f, 0.7f).tone(0.155f, 0.f).write("no_call"), kGap, kLongest);
		ASSERT_EQ(calls.size(), 1u);
		EXPECT_NEAR(calls[0].first, 0.835f - kMargin, kNear);
		EXPECT_FLOAT_EQ(calls[0].second, kLongest);
	}

	// Several sounds with silence between and none standing out as a call: from the first, not from the loudest.
	TEST(AudioCuts, ARecordingOfSeveralSoundsStartsAtTheFirst) {
		ASSERT_TRUE(audio());
		const auto calls = audio()->findCalls(Recording().tone(0.15f, 0.f).tone(0.02f, 0.4f).tone(0.9f, 0.f).tone(0.02f, 0.7f).tone(0.9f, 0.f).write("several"), kGap, kLongest);
		ASSERT_FALSE(calls.empty());
		EXPECT_NEAR(calls[0].first, 0.15f - kMargin, kNear);
	}

	// A recording that is what these cuts are made for keeps them.
	TEST(AudioCuts, AClearRecordingKeepsItsCalls) {
		ASSERT_TRUE(audio());
		const auto calls = audio()->findCalls(Recording().tone(0.2f, 0.f).tone(0.3f, 0.5f).tone(0.5f, 0.f).tone(0.3f, 0.5f).tone(0.2f, 0.f).write("two_calls"), kGap, kLongest);
		ASSERT_EQ(calls.size(), 2u);
		EXPECT_NEAR(calls[0].first, 0.2f - kMargin, kNear);
		EXPECT_NEAR(calls[1].first, 1.f - kMargin, kNear);
	}

	// A quiet beginning that is part of the sound stays part of it.
	TEST(AudioCuts, ASoftBeginningIsKept) {
		ASSERT_TRUE(audio());
		const auto calls = audio()->findCalls(Recording().tone(0.4f, 0.f).tone(0.3f, 0.1f).tone(0.3f, 0.7f).tone(0.6f, 0.f).write("soft"), kGap, kLongest);
		ASSERT_EQ(calls.size(), 1u);
		EXPECT_NEAR(calls[0].first, 0.4f - kMargin, kNear);
	}

	// A pause shorter than the gap is inside the call: what came before it stays.
	TEST(AudioCuts, APauseInsideACallKeepsWhatCameBefore) {
		ASSERT_TRUE(audio());
		const auto calls = audio()->findCalls(Recording().tone(0.2f, 0.f).tone(0.1f, 0.3f).tone(0.1f, 0.f).tone(0.15f, 0.7f).tone(0.6f, 0.f).write("pause"), kGap, kLongest);
		ASSERT_EQ(calls.size(), 1u);
		EXPECT_NEAR(calls[0].first, 0.2f - kMargin, kNear);
	}

	// A recording that sounds nearly all its length: its usual level is the sound's own, and what is quieter in it, before
	// the loud part and after, is still played.
	TEST(AudioCuts, ARecordingFullOfSoundIsPlayedWhole) {
		ASSERT_TRUE(audio());
		const auto calls = audio()->findCalls(Recording().tone(0.2f, 0.15f).tone(0.7f, 0.6f).tone(0.3f, 0.15f).tone(0.25f, 0.f).write("full"), kGap, kLongest);
		ASSERT_EQ(calls.size(), 1u);
		EXPECT_NEAR(calls[0].first, 0.f, kNear);
		EXPECT_GT(calls[0].first + calls[0].second, 1.2f);
	}

	// Calls over a steady noise stay calls: the noise between them is not taken for more of them.
	TEST(AudioCuts, CallsOverNoiseStayApart) {
		ASSERT_TRUE(audio());
		const auto calls = audio()->findCalls(Recording().tone(0.6f, 0.05f).tone(0.3f, 0.7f).tone(0.6f, 0.05f).tone(0.3f, 0.7f).tone(0.6f, 0.05f).write("noise_bed"), kGap, kLongest);
		ASSERT_EQ(calls.size(), 2u);
		EXPECT_NEAR(calls[0].first, 0.6f - kMargin, kNear);
		EXPECT_LT(calls[0].second, 0.3f + 0.2f);
		EXPECT_NEAR(calls[1].first, 1.5f - kMargin, kNear);
	}

	// A start is judged by what will be played: something loud further on than `maxLength` does not make the long quiet
	// sound before it silence.
	TEST(AudioCuts, WhatIsTooFarToBePlayedDoesNotMoveTheStart) {
		ASSERT_TRUE(audio());
		const auto calls = audio()->findCalls(Recording().tone(3.f, 0.004f).tone(0.05f, 0.7f).write("far"), kGap, 1.f);
		ASSERT_FALSE(calls.empty());
		EXPECT_LT(calls[0].first, 0.1f);
	}

	TEST(AudioCuts, AFileThatCannotBeReadHasNoCalls) {
		ASSERT_TRUE(audio());
		EXPECT_TRUE(audio()->findCalls("sounds/does_not_exist.wav", kGap, kLongest).empty());
	}

	// Copies of one loop started each from a place of its own in it: from where they are asked to, wrapped round its
	// length; from its start by default.
	TEST(AudioTest, AVoiceStartsWhereItIsAskedTo) {
		ASSERT_TRUE(audio());
		const auto wav = writeWav().string();
		const uint32_t start = audio()->startVoice(wav, true, false);
		const uint32_t quarter = audio()->startVoice(wav, true, false, 0.25f);
		const uint32_t round = audio()->startVoice(wav, true, false, 1.75f);
		ASSERT_NE(start, 0u);
		ASSERT_NE(quarter, 0u);
		ASSERT_NE(round, 0u);
		EXPECT_NEAR(audio()->voiceAt(start), 0.f, 1e-3f);
		EXPECT_NEAR(audio()->voiceAt(quarter), 0.25f, 1e-3f);
		EXPECT_NEAR(audio()->voiceAt(round), 0.75f, 1e-3f);
		for (const uint32_t voice : { start, quarter, round }) {
			audio()->stopVoice(voice);
		}
		EXPECT_EQ(audio()->voiceAt(quarter), 0.f) << "a voice stopped is nowhere";
	}

	// A recording is decoded off this thread: its voice waits for it, not ended meanwhile, then plays from where it was asked
	// to. Nothing asking for it, it is let go of.
	TEST(AudioTest, ARecordingIsHeldOnlyWhileItIsPlayed) {
		ASSERT_TRUE(audio());
		for (int i = 0; i < 40; ++i) {
			audio()->update(2.f);
		}
		const size_t held = audio()->recordingsHeld();
		EXPECT_EQ(held, 0u) << "what the other tests played";
		const auto longOne = writeWav(60).string();
		const uint32_t voice = audio()->startVoice(longOne, true, false, 0.5f);
		const uint32_t slice = audio()->startSlice(longOne, 40.f, 5.f, 1.f);
		ASSERT_NE(voice, 0u);
		ASSERT_NE(slice, 0u);
		EXPECT_EQ(audio()->recordingsHeld(), held + 1);
		for (int i = 0; i < 1000 && audio()->voiceAt(slice) < 0.6f; ++i) {
			EXPECT_FALSE(audio()->voiceEnded(slice));
			EXPECT_FALSE(audio()->voiceEnded(voice));
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
			audio()->update(0.f);
		}
		EXPECT_NEAR(audio()->voiceAt(voice), 0.5f, 0.05f);
		EXPECT_NEAR(audio()->voiceAt(slice), 40.f / 60.f, 0.05f);
		EXPECT_FALSE(audio()->voiceEnded(slice));
		audio()->stopVoice(voice);
		audio()->stopVoice(slice);
		for (int i = 0; i < 40; ++i) {
			audio()->update(2.f);
		}
		EXPECT_EQ(audio()->recordingsHeld(), held);
		const uint32_t again = audio()->startVoice(longOne, false, false);
		EXPECT_NE(again, 0u) << "asked for again, it is there again";
		audio()->stopVoice(again);
	}

	// Whoever asks for a recording goes on at once, and a file that is none, found out on the way, ends its voice, played by
	// no other after.
	TEST(AudioTest, AFileThatIsNoRecordingEndsItsVoice) {
		ASSERT_TRUE(audio());
		const auto path = (std::filesystem::temp_directory_path() / "sfe_no_recording.wav").string();
		std::ofstream(path, std::ios::binary) << "this is no recording";
		for (const bool stream : { false, true }) {
			const uint32_t voice = audio()->startVoice(path, true, stream);
			ASSERT_NE(voice, 0u);
			EXPECT_FALSE(audio()->voiceEnded(voice)) << "still being opened";
			for (int i = 0; i < 1000 && !audio()->voiceEnded(voice); ++i) {
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
				audio()->update(0.f);
			}
			EXPECT_TRUE(audio()->voiceEnded(voice)) << (stream ? "a stream" : "decoded");
			EXPECT_EQ(audio()->startVoice(path, true, stream), 0u) << (stream ? "a stream" : "decoded");
			audio()->stopVoice(voice);
		}
	}

	// One set while its recording is still being opened is heard as it was set once that is there; one stopped meanwhile is
	// gone, and its recording with it.
	TEST(AudioTest, AVoiceIsSetAndStoppedWhileItsRecordingIsOpened) {
		ASSERT_TRUE(audio());
		const auto longOne = writeWav(60).string();
		for (const bool stream : { false, true }) {
			audio()->stopVoice(audio()->startVoice(longOne, true, stream));
			const uint32_t voice = audio()->startVoice(longOne, true, stream, 0.5f);
			ASSERT_NE(voice, 0u);
			SystemsModule::AudioSystem::Enclosure room;
			room.size = { 4.f, 4.f, 4.f };
			room.walls = 7.f;
			audio()->setEnclosure(room);
			SystemsModule::AudioSystem::VoiceParams params;
			params.pos = { 100.f, 0.f, 0.f };
			audio()->setVoice(voice, params);
			const bool outside = audio()->behindWalls(voice);
			for (int i = 0; i < 200; ++i) {
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
				audio()->update(0.f);
			}
			EXPECT_EQ(audio()->behindWalls(voice), outside) << "told alike before its recording was there and after";
			EXPECT_NEAR(audio()->voiceAt(voice), 0.5f, 0.05f);
			EXPECT_FALSE(audio()->voiceEnded(voice));
			audio()->setEnclosure({});
			audio()->stopVoice(voice);
		}
	}

	// A room the listener is in, turned a quarter about the vertical, 4 m long across the world's x: what sounds outside
	// its box is heard through its walls, what sounds inside it and what is not in the world as it is; in the open air
	// nothing is.
	TEST(AudioTest, WhatSoundsOutsideARoomIsHeardThroughItsWalls) {
		ASSERT_TRUE(audio());
		SystemsModule::AudioSystem::Enclosure room;
		room.frame[0] = Math::Vec4(0.f, 0.f, -1.f, 0.f);
		room.frame[2] = Math::Vec4(1.f, 0.f, 0.f, 0.f);
		room.frame[3] = Math::Vec4(10.f, 0.f, 0.f, 1.f);
		room.size = { 2.f, 1.5f, 4.f };
		room.walls = 0.6f;
		const Math::Vec3 within{ 11.5f, 0.f, 0.f };
		const Math::Vec3 beside{ 10.f, 0.f, 1.5f };
		EXPECT_FALSE(SystemsModule::AudioSystem::outside(room, within));
		EXPECT_TRUE(SystemsModule::AudioSystem::outside(room, beside));
		EXPECT_FALSE(SystemsModule::AudioSystem::outside({}, beside)) << "the open air has no walls";

		const auto wav = writeWav().string();
		const uint32_t voice = audio()->startVoice(wav, true, false);
		ASSERT_NE(voice, 0u);
		SystemsModule::AudioSystem::VoiceParams params;
		audio()->setEnclosure(room);
		params.pos = beside;
		audio()->setVoice(voice, params);
		EXPECT_TRUE(audio()->behindWalls(voice));
		params.pos = within;
		audio()->setVoice(voice, params);
		EXPECT_FALSE(audio()->behindWalls(voice));
		params.pos = beside;
		params.spatial = false;
		audio()->setVoice(voice, params);
		EXPECT_FALSE(audio()->behindWalls(voice)) << "music and the UI are not in the world";
		params.spatial = true;
		audio()->setVoice(voice, params);
		EXPECT_TRUE(audio()->behindWalls(voice));
		audio()->setEnclosure({});
		audio()->setVoice(voice, params);
		EXPECT_FALSE(audio()->behindWalls(voice)) << "out in the open again";
		audio()->stopVoice(voice);
	}

	// What stands between a sound and the listener: nothing leaves all of it; each thing across the way a share of its
	// volume and of the highest it is heard up to (Params Audio's obstacle numbers: 0.9, 0.8), never duller than the
	// least (700 Hz).
	TEST(AudioTest, EachThingBetweenTakesAShareAndTheHighs) {
		using SystemsModule::AudioSystem;
		EXPECT_EQ(AudioSystem::obstructed(0.f).gain, 1.f);
		EXPECT_EQ(AudioSystem::obstructed(0.f).cutoff, 20000.f);
		EXPECT_NEAR(AudioSystem::obstructed(2.f).gain, 0.81f, 1e-4f);
		EXPECT_NEAR(AudioSystem::obstructed(2.f).cutoff, 12800.f, 1.f);
		EXPECT_NEAR(AudioSystem::obstructed(40.f).cutoff, 700.f, 1e-3f) << "no duller than the least";
		EXPECT_LT(AudioSystem::obstructed(3.f).gain, AudioSystem::obstructed(2.f).gain);
	}

	// Every sound in the world is heard past what stands between it and the listener, as whoever knows of it tells
	// (setObstacles): found as it starts, eased to what is found after as it moves; a sound not in the world never is;
	// what an owner told goes with it.
	TEST(AudioTest, ASoundInTheWorldIsHeardPastWhatStandsBetween) {
		ASSERT_TRUE(audio());
		const auto wav = writeWav().string();
		const int owner = 0;
		// Three things stand between the listener and anything past x 50.
		audio()->setObstacles(&owner, [](const Math::Vec3&, const Math::Vec3& sound) { return sound.x > 50.f ? 3.f : 0.f; });
		const uint32_t voice = audio()->startVoice(wav, true, false);
		ASSERT_NE(voice, 0u);
		SystemsModule::AudioSystem::VoiceParams params;
		params.pos = { 100.f, 0.f, 0.f };
		audio()->setVoice(voice, params);
		EXPECT_FLOAT_EQ(audio()->obstaclesOf(voice), 3.f) << "not found as it started";

		params.pos = { 0.f, 0.f, 0.f };
		audio()->setVoice(voice, params);
		for (int frame = 0; frame < 600 && audio()->obstaclesOf(voice) > 0.01f; ++frame) {
			step();
		}
		EXPECT_LT(audio()->obstaclesOf(voice), 0.01f) << "still heard behind what it moved out from behind";

		params.pos = { 100.f, 0.f, 0.f };
		params.spatial = false;
		audio()->setVoice(voice, params);
		EXPECT_EQ(audio()->obstaclesOf(voice), 0.f) << "music and the UI are not in the world";

		audio()->setObstacles(&owner, {});
		const uint32_t after = audio()->startVoice(wav, true, false);
		ASSERT_NE(after, 0u);
		params.spatial = true;
		audio()->setVoice(after, params);
		EXPECT_EQ(audio()->obstaclesOf(after), 0.f) << "what its owner took away still stood between";
		audio()->stopVoice(voice);
		audio()->stopVoice(after);
	}

	// The mass law: walls hold back nothing up to the frequency their weight sets, the lighter the higher -- a tent's
	// canvas about 370 Hz, sheet steel about 32.
	TEST(AudioTest, HeavierWallsHoldBackLowerSounds) {
		EXPECT_NEAR(SystemsModule::AudioSystem::wallsCorner(0.6f), 373.1f, 1.f);
		EXPECT_NEAR(SystemsModule::AudioSystem::wallsCorner(7.f), 32.0f, 0.2f);
		EXPECT_GT(SystemsModule::AudioSystem::wallsCorner(0.6f), SystemsModule::AudioSystem::wallsCorner(7.f));
		EXPECT_EQ(SystemsModule::AudioSystem::wallsCorner(0.f), 0.f);
	}

	// A room rings at the lowest note along each of its sides: the speed of sound over twice the side.
	TEST(AudioTest, ARoomRingsAtItsSidesLowestNotes) {
		const Math::Vec3 notes = SystemsModule::AudioSystem::modesOf({ 2.f, 1.6f, 1.3f });
		EXPECT_NEAR(notes.x, 85.75f, 0.05f);
		EXPECT_NEAR(notes.y, 107.19f, 0.05f);
		EXPECT_NEAR(notes.z, 131.92f, 0.05f);
		EXPECT_EQ(SystemsModule::AudioSystem::modesOf({ 0.f, 1.f, 1.f }).x, 0.f);
	}

	// The mix is kept for the seconds asked, two ears of however many channels, and written once whole, with how loud it was.
	TEST(HeardRecorder, KeepsTheMixForTheSecondsAsked) {
		namespace Heard = SystemsModule::HeardRecorder;
		const auto path = std::filesystem::temp_directory_path() / "sfe_heard_test.wav";
		std::filesystem::remove(path);
		const std::vector<float> block(480 * 4, 0.5f);
		Heard::take(block.data(), 480, 4, 48000); // nobody asked
		Json::Value args;
		args["path"] = path.string();
		args["seconds"] = 0.1f;
		EXPECT_EQ(Heard::command(args), "recording");
		for (int i = 0; i < 9; ++i) {
			Heard::take(block.data(), 480, 4, 48000);
		}
		EXPECT_TRUE(Heard::running());
		EXPECT_EQ(Heard::command({}), "recording");
		Heard::take(block.data(), 480, 4, 48000);
		EXPECT_FALSE(Heard::running());
		const auto said = Heard::command({});
		EXPECT_NE(said.find("rms -6 dB, peak -6 dB"), std::string::npos) << said;
		EXPECT_EQ(std::filesystem::file_size(path), 44u + 4800u * 2 * 2);
		std::filesystem::remove(path);
	}
}

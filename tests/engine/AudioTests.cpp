#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "EngineTestFixture.h"
#include "componentsModule/AudioSourceComponent.h"
#include "componentsModule/TransformComponent.h"
#include "ecss/Registry.h"
#include "systemsModule/systems/AudioSystem.h"

namespace SFE::EngineTests {
	using ComponentsModule::TransformComponent;

	namespace {
		// A second of silence: 16-bit mono PCM.
		std::filesystem::path writeWav() {
			constexpr uint32_t kRate = 48000;
			constexpr uint32_t kDataSize = kRate * 2;
			const auto path = std::filesystem::temp_directory_path() / "sfe_audio_test.wav";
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
}

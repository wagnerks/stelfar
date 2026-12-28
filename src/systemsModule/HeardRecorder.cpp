#include "HeardRecorder.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <vector>

#include <json/value.h>

#include "core/FileSystem.h"

namespace SFE::SystemsModule::HeardRecorder {
	namespace {
		constexpr float kLongest = 120.f;
		constexpr size_t kMostRate = 192000;
		constexpr uint32_t kEars = 2;

		// Whose the samples are: the audio thread's while Running, the main thread's otherwise.
		enum class Stage { Idle, Running, Whole };
		std::atomic<Stage> stage{ Stage::Idle };
		std::vector<float> samples; // two ears'
		float seconds = 0.f;
		size_t taken = 0;           // of them
		uint32_t ratedAt = 0;
		std::string to;
		std::string last = "none yet";

		template<class T>
		void put(std::ofstream& file, const T value) {
			file.write(reinterpret_cast<const char*>(&value), sizeof(value));
		}

		void write() {
			double sum = 0.0;
			float peak = 0.f;
			for (size_t i = 0; i < taken; ++i) {
				sum += static_cast<double>(samples[i]) * samples[i];
				peak = (std::max)(peak, std::fabs(samples[i]));
			}
			std::error_code ignored;
			std::filesystem::create_directories(std::filesystem::path(to).parent_path(), ignored);
			std::ofstream file(to, std::ios::binary);
			const auto bytes = static_cast<uint32_t>(taken * sizeof(int16_t));
			file.write("RIFF", 4);
			put(file, 36u + bytes);
			file.write("WAVEfmt ", 8);
			put(file, 16u);
			put(file, uint16_t{ 1 });
			put(file, static_cast<uint16_t>(kEars));
			put(file, ratedAt);
			put(file, ratedAt * kEars * 2u);
			put(file, static_cast<uint16_t>(kEars * 2u));
			put(file, uint16_t{ 16 });
			file.write("data", 4);
			put(file, bytes);
			for (size_t i = 0; i < taken; ++i) {
				put(file, static_cast<int16_t>(std::lround(std::clamp(samples[i], -1.f, 1.f) * 32767.f)));
			}
			const auto decibels = [](const double level) { return std::to_string(static_cast<int>(std::lround(20.0 * std::log10((std::max)(level, 1e-6))))); };
			last = file.good() ? "written: " + to + ", rms " + decibels(std::sqrt(sum / static_cast<double>((std::max)(taken, size_t{ 1 })))) + " dB, peak " + decibels(peak) + " dB"
				: "not written: " + to;
		}
	}

	bool running() {
		return stage.load(std::memory_order_acquire) == Stage::Running;
	}

	void take(const float* mix, const uint64_t frames, const uint32_t channels, const uint32_t rate) {
		if (!running() || channels == 0) {
			return;
		}
		ratedAt = rate;
		const size_t whole = (std::min)(static_cast<size_t>(seconds * static_cast<float>(rate)) * kEars, samples.size());
		for (uint64_t f = 0; f < frames && taken + kEars <= whole; ++f) {
			for (uint32_t ear = 0; ear < kEars; ++ear) {
				samples[taken++] = mix[f * channels + (std::min)(ear, channels - 1)];
			}
		}
		if (taken + kEars > whole) {
			stage.store(Stage::Whole, std::memory_order_release);
		}
	}

	const char* commandHelp() {
		return "What the listener hears, as a WAV: {\"path\": \"heard.wav\", \"seconds\": 5} starts one (the path under the content root unless "
			"absolute); {} says how far it is or how the last one ended (\"written: <path>, rms <dB>, peak <dB>\" once it is whole). "
			"A hidden window's too.";
	}

	std::string command(const Json::Value& args) {
		if (stage.load(std::memory_order_acquire) == Stage::Whole) {
			write();
			stage.store(Stage::Idle, std::memory_order_relaxed);
		}
		if (running()) {
			return "recording";
		}
		if (!args.isObject() || args.empty()) {
			return last;
		}
		seconds = std::clamp(args.get("seconds", 5.f).asFloat(), 0.1f, kLongest);
		to = FileSystem::resolve(args.get("path", "heard.wav").asString()).string();
		samples.assign(static_cast<size_t>(seconds * static_cast<float>(kMostRate)) * kEars, 0.f);
		taken = 0;
		stage.store(Stage::Running, std::memory_order_release);
		return "recording";
	}
}

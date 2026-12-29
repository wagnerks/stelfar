#pragma once

#include <cstdint>
#include <string>

namespace Json { class Value; }

namespace SFE::SystemsModule::HeardRecorder {
	// What the listener hears, kept as a WAV for a check of how loud a thing is and where from: the whole mix as it goes to
	// the device, at the master volume, of a hidden window too, whose sounds are mixed as ever and reach no one.

	// The bridge's `heard` (commandHelp). Main thread.
	std::string command(const Json::Value& args);
	const char* commandHelp();
	// Whether one is being kept now.
	bool running();
	// Audio thread: a block of the mix, `frames` of `channels` floats one after another at `rate` Hz.
	void take(const float* mix, uint64_t frames, uint32_t channels, uint32_t rate);
}

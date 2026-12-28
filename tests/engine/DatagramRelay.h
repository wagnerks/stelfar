#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <thread>

namespace SFE::EngineTests {
	// The way between a session's host and its clients within this machine, which can be cut: clients join at `at`, and what
	// they say goes on to the host at `to`, and back, each by a socket of its own, so that the host tells them apart. Cut,
	// nothing gets through either way and neither end is told, as when a cable is pulled out.
	class DatagramRelay {
	public:
		DatagramRelay(uint16_t at, uint16_t to);
		~DatagramRelay();

		void cut(bool now) { mCut = now; }

	private:
		// Whatever has come to each socket passed on.
		void pass();

		const uint16_t mTo;
		uint64_t mFront = 0;                    // the clients' side
		std::map<uint16_t, uint64_t> mBehind;   // by a client's port, the socket that speaks for it to the host
		std::atomic<bool> mCut = false;
		std::jthread mPassing;
	};
}

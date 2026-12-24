#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stop_token>
#include <thread>

#include "Transport.h"

struct _ENetHost;

namespace SFE::Network {
	// Transport over UDP by address, with ENet's reliable and sequenced channels.
	//
	// ENet answers the others only while it is served, and an application polls nothing for as long as it loads or builds
	// its shaders: silent for tens of seconds, it would be taken for gone, and take them for gone itself. So while nobody
	// polls, a thread of the transport's own serves it, and what comes is kept for the next poll, in its order.
	class EnetTransport final : public Transport {
	public:
		EnetTransport();
		~EnetTransport() override;

		bool host(const std::string& address, uint16_t port, uint32_t maxPeers) override;
		bool connect(const std::string& address, uint16_t port) override;
		void send(Peer peer, Channel channel, const void* data, size_t size) override;
		void poll(std::vector<Event>& events) override;
		void disconnect(Peer peer) override;
		float roundTrip(Peer peer) const override;
		float silentFor(Peer peer) const override;

	private:
		// Lets ENet send, receive and answer; what came goes to mCame. Under mMutex.
		void serve();
		void keepServed(const std::stop_token& stop);

		mutable std::mutex mMutex; // all of ENet's, and what is below
		_ENetHost* mHost = nullptr;
		bool mInitialised = false;
		std::vector<Event> mCame; // since the last poll
		std::chrono::steady_clock::time_point mPolled;
		std::condition_variable_any mStopped;
		std::jthread mKeeper; // from the host's or the client's start on
	};
}

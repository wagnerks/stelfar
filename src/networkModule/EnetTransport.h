#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stop_token>
#include <thread>

#include "NetworkSettings.h"
#include "Transport.h"

struct _ENetHost;

namespace SFE::Network {
	// Transport over UDP by address, with ENet's reliable and sequenced channels.
	//
	// ENet answers the others only while it is served, and an application polls nothing for as long as it loads or builds
	// its shaders: silent for tens of seconds, it would be taken for gone, and take them for gone itself. So while nobody
	// polls, a thread of the transport's own serves it, and what comes is kept for the next poll, in its order.
	//
	// How long a peer has been silent is told by every datagram of theirs, not by ENet's answers alone: those come as ENet
	// asks again, twice as late each time, so after ten seconds of silence it would find out ten more seconds later that
	// the other is back. For the same reason what waited meanwhile is sent again at once, as soon as they are heard.
	class EnetTransport final : public Transport {
	public:
		// `goneAfter`: seconds of silence after which a peer is gone (Settings::goneAfter).
		explicit EnetTransport(float goneAfter = Settings{}.goneAfter);
		~EnetTransport() override;

		bool host(const std::string& address, uint16_t port, uint32_t maxPeers) override;
		bool connect(const std::string& address, uint16_t port) override;
		void send(Peer peer, Channel channel, const void* data, size_t size) override;
		void poll(std::vector<Event>& events) override;
		void disconnect(Peer peer) override;
		float roundTrip(Peer peer) const override;
		float silentFor(Peer peer) const override;
		std::string addressOf(Peer peer) const override;

	private:
		// Of each peer: ENet's count of the bytes come from them as last looked at, and when it last changed.
		struct Heard {
			uint32_t bytes = 0;
			std::chrono::steady_clock::time_point at;
		};
		// Lets ENet send, receive and answer; what came goes to mCame. Under mMutex.
		void serve();
		// Under mMutex: who has been heard since, and who for too long has not.
		void listen();
		void take(Event::Type type, Peer peer, bool said);
		void keepServed(const std::stop_token& stop);

		mutable std::mutex mMutex; // all of ENet's, and what is below
		_ENetHost* mHost = nullptr;
		bool mInitialised = false;
		const float mGoneAfter;
		std::vector<Heard> mHeard;
		std::vector<Event> mCame; // since the last poll
		std::chrono::steady_clock::time_point mPolled;
		std::condition_variable_any mStopped;
		std::jthread mKeeper; // from the host's or the client's start on
	};
}

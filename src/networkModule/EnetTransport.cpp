#include "EnetTransport.h"

#include <algorithm>
#include <iterator>

#include "core/Engine.h"
#include "logsModule/logger.h"

#include <enet/enet.h> // last: Windows' own headers come with it, their min and max too

namespace SFE::Network {
	namespace {
		constexpr size_t kChannels = static_cast<size_t>(Transport::Channel::Count);
		// Not polled for this long, ENet is served without the application: far less than anyone waits for an answer, and
		// more than a frame, so that a game that runs is left to itself.
		constexpr auto kUnpolled = std::chrono::milliseconds(100);
		// Said with a disconnect: by one that falls silent there is nothing to say, and ENet gives nought.
		constexpr enet_uint32 kGoodbye = 1;
		// How many times over a quiet peer is asked whether it is there before it is taken for gone; ENet asks twice a second.
		constexpr float kAsked = 5.f;
		// Heard again after this much silence, what waits to be sent again is not left waiting.
		constexpr auto kSilence = std::chrono::seconds(1);

		// ENet left to give a peer up by itself no sooner than `goneAfter`, and to ask often enough within it.
		void setPatience(ENetPeer* peer, const float goneAfter) {
			const auto most = static_cast<enet_uint32>(goneAfter * 1000.f);
			enet_peer_timeout(peer, 0, most, most);
			enet_peer_ping_interval(peer, (std::min)(static_cast<enet_uint32>(goneAfter * 1000.f / kAsked), static_cast<enet_uint32>(ENET_PEER_PING_INTERVAL)));
		}

		// What was sent reliably and never answered, due to be sent again now: ENet leaves twice as long each time.
		void sendAgainNow(const ENetHost& host, ENetPeer& peer) {
			const enet_uint32 usual = peer.roundTripTime + 4 * peer.roundTripTimeVariance;
			for (auto* at = enet_list_begin(&peer.sentReliableCommands); at != enet_list_end(&peer.sentReliableCommands); at = enet_list_next(at)) {
				auto* command = reinterpret_cast<ENetOutgoingCommand*>(at);
				command->roundTripTimeout = (std::min)(command->roundTripTimeout, usual);
			}
			peer.nextTimeout = host.serviceTime;
		}
	}

	EnetTransport::EnetTransport(const float goneAfter) : mGoneAfter(goneAfter) {
		mInitialised = enet_initialize() == 0;
		if (!mInitialised) {
			LogsModule::Logger::LOG_ERROR("network: ENet did not start");
		}
	}

	EnetTransport::~EnetTransport() {
		mKeeper = {}; // stopped and waited for
		if (mHost) {
			for (size_t i = 0; i < mHost->peerCount; ++i) {
				if (mHost->peers[i].state == ENET_PEER_STATE_CONNECTED) {
					enet_peer_disconnect_now(&mHost->peers[i], kGoodbye);
				}
			}
			enet_host_flush(mHost);
			enet_host_destroy(mHost);
		}
		if (mInitialised) {
			enet_deinitialize();
		}
	}

	bool EnetTransport::host(const std::string& at, uint16_t port, uint32_t maxPeers) {
		const std::lock_guard lock(mMutex);
		if (!mInitialised || mHost) {
			return false;
		}
		ENetAddress address{};
		address.host = ENET_HOST_ANY;
		if (!at.empty() && enet_address_set_host(&address, at.c_str()) != 0) {
			LogsModule::Logger::LOG_ERROR("network: cannot resolve %s", at.c_str());
			return false;
		}
		address.port = port;
		mHost = enet_host_create(&address, maxPeers, kChannels, 0, 0);
		if (!mHost) {
			LogsModule::Logger::LOG_ERROR("network: cannot listen on port %u", static_cast<unsigned>(port));
			return false;
		}
		mHeard.resize(mHost->peerCount);
		mKeeper = std::jthread([this](const std::stop_token& stop) { keepServed(stop); });
		return true;
	}

	bool EnetTransport::connect(const std::string& address, uint16_t port) {
		const std::lock_guard lock(mMutex);
		if (!mInitialised || mHost) {
			return false;
		}
		mHost = enet_host_create(nullptr, 1, kChannels, 0, 0);
		if (!mHost) {
			return false;
		}
		mHeard.resize(mHost->peerCount);
		ENetAddress to{};
		if (enet_address_set_host(&to, address.c_str()) != 0) {
			LogsModule::Logger::LOG_ERROR("network: cannot resolve %s", address.c_str());
			return false;
		}
		to.port = port;
		if (!enet_host_connect(mHost, &to, kChannels, 0)) {
			return false;
		}
		mKeeper = std::jthread([this](const std::stop_token& stop) { keepServed(stop); });
		return true;
	}

	void EnetTransport::send(Peer peer, Channel channel, const void* data, size_t size) {
		const std::lock_guard lock(mMutex);
		if (!mHost || peer >= mHost->peerCount || mHost->peers[peer].state != ENET_PEER_STATE_CONNECTED) {
			return;
		}
		const enet_uint32 flags = channel == Channel::Reliable ? ENET_PACKET_FLAG_RELIABLE : 0;
		ENetPacket* packet = enet_packet_create(data, size, flags);
		if (enet_peer_send(&mHost->peers[peer], static_cast<enet_uint8>(channel), packet) != 0) {
			enet_packet_destroy(packet);
		}
	}

	void EnetTransport::poll(std::vector<Event>& events) {
		const std::lock_guard lock(mMutex);
		serve();
		events.insert(events.end(), std::make_move_iterator(mCame.begin()), std::make_move_iterator(mCame.end()));
		mCame.clear();
		mPolled = std::chrono::steady_clock::now();
	}

	void EnetTransport::keepServed(const std::stop_token& stop) {
		std::unique_lock lock(mMutex);
		while (!stop.stop_requested()) {
			mStopped.wait_for(lock, stop, kUnpolled, [] { return false; });
			if (std::chrono::steady_clock::now() - mPolled >= kUnpolled) {
				serve();
			}
		}
	}

	void EnetTransport::serve() {
		if (!mHost) {
			return;
		}
		ENetEvent event;
		while (enet_host_service(mHost, &event, 0) > 0) {
			const auto peer = static_cast<Peer>(event.peer - mHost->peers);
			switch (event.type) {
			case ENET_EVENT_TYPE_CONNECT:
				setPatience(event.peer, mGoneAfter);
				mHeard[peer] = { event.peer->incomingDataTotal, std::chrono::steady_clock::now() };
				take(Event::Type::Connected, peer, false);
				break;
			case ENET_EVENT_TYPE_DISCONNECT:
				take(Event::Type::Disconnected, peer, event.data == kGoodbye);
				break;
			case ENET_EVENT_TYPE_RECEIVE:
				take(Event::Type::Received, peer, false);
				mCame.back().channel = static_cast<Channel>(event.channelID);
				mCame.back().data.assign(event.packet->data, event.packet->data + event.packet->dataLength);
				enet_packet_destroy(event.packet);
				break;
			default:
				break;
			}
		}
		listen();
		enet_host_flush(mHost);
	}

	void EnetTransport::take(const Event::Type type, const Peer peer, const bool said) {
		Event out;
		out.type = type;
		out.peer = peer;
		out.came = Engine::clockSeconds();
		out.said = said;
		mCame.push_back(std::move(out));
	}

	void EnetTransport::listen() {
		const auto now = std::chrono::steady_clock::now();
		for (size_t i = 0; i < mHost->peerCount; ++i) {
			auto& peer = mHost->peers[i];
			auto& heard = mHeard[i];
			if (peer.state != ENET_PEER_STATE_CONNECTED) {
				continue;
			}
			if (peer.incomingDataTotal != heard.bytes) {
				if (now - heard.at >= kSilence) {
					sendAgainNow(*mHost, peer);
				}
				heard = { peer.incomingDataTotal, now };
			}
			else if (std::chrono::duration<float>(now - heard.at).count() >= mGoneAfter) {
				enet_peer_reset(&peer);
				take(Event::Type::Disconnected, static_cast<Peer>(i), false);
			}
		}
	}

	void EnetTransport::disconnect(Peer peer) {
		const std::lock_guard lock(mMutex);
		if (mHost && peer < mHost->peerCount) {
			enet_peer_disconnect(&mHost->peers[peer], kGoodbye);
		}
	}

	float EnetTransport::roundTrip(Peer peer) const {
		const std::lock_guard lock(mMutex);
		return mHost && peer < mHost->peerCount ? static_cast<float>(mHost->peers[peer].roundTripTime) / 1000.f : 0.f;
	}

	float EnetTransport::silentFor(Peer peer) const {
		const std::lock_guard lock(mMutex);
		if (!mHost || peer >= mHost->peerCount || mHost->peers[peer].state != ENET_PEER_STATE_CONNECTED) {
			return 0.f;
		}
		return std::chrono::duration<float>(std::chrono::steady_clock::now() - mHeard[peer].at).count();
	}

	std::string EnetTransport::addressOf(Peer peer) const {
		const std::lock_guard lock(mMutex);
		char name[64]{};
		return mHost && peer < mHost->peerCount && enet_address_get_host_ip(&mHost->peers[peer].address, name, sizeof(name)) == 0 ? name : std::string{};
	}
}

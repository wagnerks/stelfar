#include "EnetTransport.h"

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
	}

	EnetTransport::EnetTransport() {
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
					enet_peer_disconnect_now(&mHost->peers[i], 0);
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
			Event out;
			out.peer = static_cast<Peer>(event.peer - mHost->peers);
			out.came = Engine::clockSeconds();
			switch (event.type) {
			case ENET_EVENT_TYPE_CONNECT:
				out.type = Event::Type::Connected;
				break;
			case ENET_EVENT_TYPE_DISCONNECT:
				out.type = Event::Type::Disconnected;
				break;
			case ENET_EVENT_TYPE_RECEIVE:
				out.type = Event::Type::Received;
				out.channel = static_cast<Channel>(event.channelID);
				out.data.assign(event.packet->data, event.packet->data + event.packet->dataLength);
				enet_packet_destroy(event.packet);
				break;
			default:
				continue;
			}
			mCame.push_back(std::move(out));
		}
		enet_host_flush(mHost);
	}

	void EnetTransport::disconnect(Peer peer) {
		const std::lock_guard lock(mMutex);
		if (mHost && peer < mHost->peerCount) {
			enet_peer_disconnect(&mHost->peers[peer], 0);
		}
	}

	float EnetTransport::roundTrip(Peer peer) const {
		const std::lock_guard lock(mMutex);
		return mHost && peer < mHost->peerCount ? static_cast<float>(mHost->peers[peer].roundTripTime) / 1000.f : 0.f;
	}

	float EnetTransport::silentFor(Peer peer) const {
		const std::lock_guard lock(mMutex);
		if (!mHost || peer >= mHost->peerCount) {
			return 0.f;
		}
		// Both on ENet's own clock, whole milliseconds that go round: their difference holds over the turn.
		return static_cast<float>(static_cast<enet_uint32>(enet_time_get() - mHost->peers[peer].lastReceiveTime)) / 1000.f;
	}
}

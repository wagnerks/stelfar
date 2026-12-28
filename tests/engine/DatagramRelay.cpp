#include "DatagramRelay.h"

#include <array>
#include <chrono>
#include <stdexcept>

#include <enet/enet.h> // last: Windows' own headers come with it

namespace SFE::EngineTests {
	namespace {
		// ENet's sockets, a number either way: Windows' or a descriptor.
		ENetSocket socketOf(const uint64_t kept) {
			return static_cast<ENetSocket>(kept);
		}

		ENetAddress here(const uint16_t port) {
			ENetAddress address{};
			enet_address_set_host_ip(&address, "127.0.0.1");
			address.port = port;
			return address;
		}

		uint64_t openAt(const uint16_t port) {
			const auto made = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
			const auto address = here(port);
			if (made == ENET_SOCKET_NULL || enet_socket_bind(made, &address) != 0 || enet_socket_set_option(made, ENET_SOCKOPT_NONBLOCK, 1) != 0) {
				throw std::runtime_error("no socket for the relay");
			}
			return static_cast<uint64_t>(made);
		}
	}

	DatagramRelay::DatagramRelay(const uint16_t at, const uint16_t to) : mTo(to) {
		enet_initialize();
		mFront = openAt(at);
		mPassing = std::jthread([this](const std::stop_token& stop) {
			while (!stop.stop_requested()) {
				pass();
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		});
	}

	DatagramRelay::~DatagramRelay() {
		mPassing = {};
		enet_socket_destroy(socketOf(mFront));
		for (const auto& [client, behind] : mBehind) {
			enet_socket_destroy(socketOf(behind));
		}
		enet_deinitialize();
	}

	void DatagramRelay::pass() {
		std::array<char, 8192> bytes{};
		// Everything waiting at `from`: whose it is and what they said, given to `on` unless the way is cut.
		const auto move = [&](const uint64_t from, const auto& on) {
			for (;;) {
				ENetAddress whose{};
				ENetBuffer buffer{};
				buffer.data = bytes.data();
				buffer.dataLength = bytes.size();
				// Below nought is a word that somebody this socket spoke to is not there: of no use here.
				const int got = enet_socket_receive(socketOf(from), &whose, &buffer, 1);
				if (got <= 0) {
					return;
				}
				buffer.dataLength = static_cast<size_t>(got);
				if (!mCut) {
					on(whose, buffer);
				}
			}
		};
		move(mFront, [&](const ENetAddress& client, const ENetBuffer& buffer) {
			auto& behind = mBehind[client.port];
			if (behind == 0) {
				behind = openAt(0);
			}
			const auto host = here(mTo);
			enet_socket_send(socketOf(behind), &host, &buffer, 1);
		});
		for (const auto& [client, behind] : mBehind) {
			const auto to = here(client);
			move(behind, [&](const ENetAddress&, const ENetBuffer& buffer) { enet_socket_send(socketOf(mFront), &to, &buffer, 1); });
		}
	}
}

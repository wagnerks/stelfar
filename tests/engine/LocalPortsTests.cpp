#include <chrono>
#include <cstdint>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "editorProtocol/TcpSocket.h"
#include "networkModule/EnetTransport.h"

// Who can reach what a run listens on: the bridge's port this machine alone, a hosted session the address it was given
// or everyone. The machine's second address here is 127.0.0.2, which is always there: a socket open to all is reached on
// either, one held to an address on that one alone.
namespace SFE::EngineTests {
	namespace {
		using Network::EnetTransport;
		using Event = Network::Transport::Event;

		constexpr const char* kHere = "127.0.0.1";
		constexpr const char* kElsewhere = "127.0.0.2";

		// One of its own each time: several runs of these tests go side by side.
		uint16_t anyPort() {
			return static_cast<uint16_t>(20000 + std::random_device{}() % 20000);
		}

		// Whether a client joining at `address` gets in to a session hosted on `hostAddress`, within a second.
		bool joins(const std::string& hostAddress, const std::string& address) {
			const uint16_t port = anyPort();
			EnetTransport host;
			EnetTransport client;
			if (!host.host(hostAddress, port, 1) || !client.connect(address, port)) {
				ADD_FAILURE() << "no session on '" << hostAddress << "' port " << port;
				return false;
			}
			const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
			while (std::chrono::steady_clock::now() < until) {
				std::vector<Event> events;
				host.poll(events);
				events.clear();
				client.poll(events);
				for (const auto& event : events) {
					if (event.type == Event::Type::Connected) {
						return true;
					}
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
			return false;
		}
	}

	TEST(LocalPorts, TheBridgeListensToThisMachineAlone) {
		const uint16_t port = anyPort();
		EditorProtocol::TcpSocket listening;
		ASSERT_TRUE(listening.listen(port));

		EditorProtocol::TcpSocket here;
		EXPECT_TRUE(here.connectTo(kHere, port));
		EditorProtocol::TcpSocket elsewhere;
		EXPECT_FALSE(elsewhere.connectTo(kElsewhere, port));
	}

	// The same client, joining at 127.0.0.1, gets in to a session open to all and to one held there, and not to one held
	// to the other address. (At 127.0.0.2 one open to all is no measure: it hears, but answers from 127.0.0.1, and a client
	// takes no answer from an address it did not ask.)
	TEST(LocalPorts, ASessionIsJoinedOnTheAddressItIsHostedOnAlone) {
		EXPECT_TRUE(joins({}, kHere)) << "hosted on no address: open to all";
		EXPECT_TRUE(joins(kHere, kHere));
		EXPECT_FALSE(joins(kElsewhere, kHere));
		EXPECT_TRUE(joins(kElsewhere, kElsewhere)) << "the session held to the other address is there";
	}
}

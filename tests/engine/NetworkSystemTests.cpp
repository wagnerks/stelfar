#include <chrono>
#include <cstdint>
#include <functional>
#include <thread>

#include <gtest/gtest.h>

#include "networkModule/NetworkSystem.h"

// A session of two, host and client, both in this process and over this machine's own network.
namespace SFE::EngineTests {
	namespace {
		using namespace std::chrono_literals;

		Network::Settings hosting(const uint16_t port) {
			Network::Settings settings;
			settings.role = Network::Role::Host;
			settings.address = "127.0.0.1"; // heard by this machine alone
			settings.port = port;
			return settings;
		}
		Network::Settings joining(const uint16_t port) {
			Network::Settings settings;
			settings.role = Network::Role::Client;
			settings.address = "127.0.0.1";
			settings.port = port;
			return settings;
		}

		// Both stepped till `done`, at most a few seconds.
		bool till(Network::NetworkSystem& host, Network::NetworkSystem& client, const std::function<bool()>& done) {
			for (const auto end = std::chrono::steady_clock::now() + 5s; std::chrono::steady_clock::now() < end; std::this_thread::sleep_for(2ms)) {
				host.update(0.f);
				client.update(0.f);
				if (done()) {
					return true;
				}
			}
			return false;
		}
		// Long enough for what was sent to have come.
		void aWhile(Network::NetworkSystem& host, Network::NetworkSystem& client) {
			for (int i = 0; i < 50; ++i) {
				host.update(0.f);
				client.update(0.f);
				std::this_thread::sleep_for(2ms);
			}
		}
	}

	TEST(NetworkSystem, AWorldThatIsNotTheHostsIsKnownWheneverEitherIsMade) {
		constexpr uint16_t kPort = 47113;
		Network::NetworkSystem host(hosting(kPort));
		if (host.role() != Network::Role::Host) {
			GTEST_SKIP() << "port " << kPort << " is taken";
		}
		// The host's was made before the client came, the client's once it was in.
		host.setWorld(7);
		Network::NetworkSystem client(joining(kPort));
		ASSERT_TRUE(till(host, client, [&] { return client.joined(); }));
		aWhile(host, client);
		EXPECT_FALSE(client.worldsDiffer()) << "told before this one's world was made";
		client.setWorld(8);
		EXPECT_TRUE(client.worldsDiffer());
		client.setWorld(7);
		EXPECT_FALSE(client.worldsDiffer());
		// The host's laid anew while the client is there.
		host.setWorld(9);
		EXPECT_TRUE(till(host, client, [&] { return client.worldsDiffer(); }));
		client.setWorld(9);
		EXPECT_FALSE(client.worldsDiffer());
		EXPECT_FALSE(host.worldsDiffer());
	}

	TEST(NetworkSystem, AHostNotToldOfItsWorldIsNotTakenForAnother) {
		constexpr uint16_t kPort = 47114;
		Network::NetworkSystem host(hosting(kPort));
		if (host.role() != Network::Role::Host) {
			GTEST_SKIP() << "port " << kPort << " is taken";
		}
		Network::NetworkSystem client(joining(kPort));
		client.setWorld(8);
		ASSERT_TRUE(till(host, client, [&] { return client.joined(); }));
		aWhile(host, client);
		EXPECT_FALSE(client.worldsDiffer());
		host.setWorld(7);
		EXPECT_TRUE(till(host, client, [&] { return client.worldsDiffer(); }));
	}
}

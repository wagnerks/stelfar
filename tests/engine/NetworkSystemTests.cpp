#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "core/Engine.h"
#include "networkModule/EnetTransport.h"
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

	// One who has gone without a word is silent; one who is only busy is not, its transport answers for it.
	TEST(NetworkSystem, WhoIsGoneIsSilentAndWhoIsBusyIsNot) {
		constexpr uint16_t kPort = 47117;
		Network::EnetTransport host;
		if (!host.host("127.0.0.1", kPort, 2)) {
			GTEST_SKIP() << "port " << kPort << " is taken";
		}
		Network::EnetTransport busy;
		ASSERT_TRUE(busy.connect("127.0.0.1", kPort));
		std::vector<Network::Transport::Event> there;
		for (const auto end = std::chrono::steady_clock::now() + 5s; there.empty() && std::chrono::steady_clock::now() < end; std::this_thread::sleep_for(2ms)) {
			host.poll(there);
		}
		ASSERT_EQ(there.size(), 1u);
		// Never polled, for longer than ENet leaves between its own questions.
		float longest = 0.f;
		for (int i = 0; i < 600; ++i) {
			host.poll(there);
			longest = (std::max)(longest, host.silentFor(there[0].peer));
			std::this_thread::sleep_for(2ms);
		}
		EXPECT_LT(longest, 1.f);
		EXPECT_GT(longest, 0.f);
	}

	TEST(NetworkSystem, OneDroppedIsGoneAtOnceAndTheirNumberIsFree) {
		constexpr uint16_t kPort = 47118;
		Network::NetworkSystem host(hosting(kPort));
		if (host.role() != Network::Role::Host) {
			GTEST_SKIP() << "port " << kPort << " is taken";
		}
		std::vector<Network::PlayerId> left;
		host.onLeft([&](Network::PlayerId player) { left.push_back(player); });
		int heard = 0;
		host.on(Network::kFirstGameMessage, [&](Network::PlayerId, Network::NetReader&) { ++heard; });
		Network::NetworkSystem first(joining(kPort));
		ASSERT_TRUE(till(host, first, [&] { return first.joined() && host.players().size() == 2; }));
		EXPECT_EQ(host.silentFor(Network::kHostPlayer), 0.f);
		host.drop(first.localPlayer());
		EXPECT_EQ(host.players(), std::vector<Network::PlayerId>{ Network::kHostPlayer }) << "at once, not when their transport answers";
		EXPECT_EQ(left, std::vector<Network::PlayerId>{ 1 });
		// What they still say is nobody's, and their leaving is not told twice.
		first.sendToHost(Network::kFirstGameMessage, Network::Transport::Channel::Reliable, Network::NetWriter{});
		aWhile(host, first);
		EXPECT_EQ(heard, 0);
		EXPECT_EQ(left.size(), 1u);
		Network::NetworkSystem second(joining(kPort));
		ASSERT_TRUE(till(host, second, [&] { return second.joined(); }));
		EXPECT_EQ(second.localPlayer(), 1);
		host.drop(Network::kHostPlayer);
		host.drop(7);
		EXPECT_EQ(host.players().size(), 2u) << "neither itself nor one who is not there";
	}

	// As a game that loads or builds its shaders does: joined, and nothing asked of the network for long after.
	TEST(EnetTransport, WhatIsNotPolledStillAnswersAndKeepsWhatCame) {
		constexpr uint16_t kPort = 47115;
		using Type = Network::Transport::Event::Type;
		Network::EnetTransport host;
		if (!host.host("127.0.0.1", kPort, 1)) {
			GTEST_SKIP() << "port " << kPort << " is taken";
		}
		Network::EnetTransport busy;
		ASSERT_TRUE(busy.connect("127.0.0.1", kPort));
		std::vector<Network::Transport::Event> there;
		for (const auto end = std::chrono::steady_clock::now() + 5s; there.empty() && std::chrono::steady_clock::now() < end; std::this_thread::sleep_for(2ms)) {
			host.poll(there);
		}
		ASSERT_EQ(there.size(), 1u) << "let in by a host it never polled for";
		EXPECT_EQ(there[0].type, Type::Connected);
		for (const uint8_t said : { 1, 2, 3 }) {
			host.send(there[0].peer, Network::Transport::Channel::Reliable, &said, sizeof(said));
		}
		for (int i = 0; i < 200; ++i) {
			host.poll(there);
			std::this_thread::sleep_for(2ms);
		}
		EXPECT_EQ(there.size(), 1u) << "still there";
		std::vector<Network::Transport::Event> came;
		const double read = Engine::clockSeconds();
		busy.poll(came);
		ASSERT_EQ(came.size(), 4u);
		EXPECT_EQ(came[0].type, Type::Connected);
		for (uint8_t i = 1; i < 4; ++i) {
			EXPECT_EQ(came[i].type, Type::Received);
			EXPECT_EQ(came[i].data, std::vector<uint8_t>{ i });
			EXPECT_LT(came[i].came, read - 0.1) << "when it came, not when it was read";
		}
	}

	TEST(NetworkSystem, AClientBusyWhileTheAnswerCameSetsItsClockByWhenItCame) {
		constexpr uint16_t kPort = 47116;
		Network::NetworkSystem host(hosting(kPort));
		if (host.role() != Network::Role::Host) {
			GTEST_SKIP() << "port " << kPort << " is taken";
		}
		Network::NetworkSystem client(joining(kPort));
		// Let in, and in the same update the first measure asked for.
		ASSERT_TRUE(till(host, client, [&] { return client.joined(); }));
		for (int i = 0; i < 500; ++i) {
			host.update(0.f);
			std::this_thread::sleep_for(2ms);
		}
		client.update(0.f);
		// One clock for both here: whatever the client is off by is the measure's own mistake, half the second it was away for
		// were it by when it read the answer.
		EXPECT_NEAR(client.hostTime(), host.hostTime(), 0.15);
	}
}

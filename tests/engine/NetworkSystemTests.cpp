#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <random>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "DatagramRelay.h"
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
		// Ports of its own each time: several runs of these tests go side by side.
		uint16_t anyPort() {
			return static_cast<uint16_t>(20000 + std::random_device{}() % 20000);
		}
		// Not patient: half a second's silence is enough, and a host that is not there is knocked for ten times a second.
		Network::Settings impatient(Network::Settings settings) {
			settings.goneAfter = 0.5f;
			settings.knockEvery = 0.1f;
			return settings;
		}
		// A host heard by this machine alone and its client, joined by way of a relay that can be cut.
		struct Cuttable {
			uint16_t port = anyPort();
			uint16_t front = anyPort();
			DatagramRelay way{ front, port };

			std::unique_ptr<Network::NetworkSystem> host() const { return std::make_unique<Network::NetworkSystem>(impatient(hosting(port))); }
			std::unique_ptr<Network::NetworkSystem> client() const { return std::make_unique<Network::NetworkSystem>(impatient(joining(front))); }
		};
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

	using Session = Network::NetworkSystem::Session;

	// The transport answers for a client while its world is made; there is nobody to be a player till then.
	TEST(NetworkSystem, AClientIsLetInOnceItIsUp) {
		const uint16_t port = anyPort();
		Network::NetworkSystem host(hosting(port));
		ASSERT_EQ(host.role(), Network::Role::Host);
		Network::NetworkSystem client(joining(port));
		for (int i = 0; i < 100; ++i) {
			host.update(0.f);
			std::this_thread::sleep_for(2ms);
		}
		EXPECT_EQ(host.players().size(), 1u);
		EXPECT_TRUE(till(host, client, [&] { return client.joined() && host.players().size() == 2; }));
	}

	TEST(NetworkSystem, AClientBegunBeforeTheHostIsLetInOnceTheHostIsThere) {
		const uint16_t port = anyPort();
		Network::NetworkSystem client(impatient(joining(port)));
		for (int i = 0; i < 100; ++i) {
			client.update(0.f);
			std::this_thread::sleep_for(2ms);
		}
		EXPECT_FALSE(client.joined());
		EXPECT_EQ(client.session(), Session::On);
		Network::NetworkSystem host(hosting(port));
		ASSERT_EQ(host.role(), Network::Role::Host);
		EXPECT_TRUE(till(host, client, [&] { return client.joined() && host.players().size() == 2; }));
	}

	// Silence shorter than Settings::goneAfter: the same session, and what was said meanwhile comes once they hear one another.
	TEST(NetworkSystem, AWayCutForAWhileIsWaitedOut) {
		Cuttable session;
		Network::NetworkSystem host(hosting(session.port));
		Network::NetworkSystem client(joining(session.front));
		int heard = 0;
		host.on(Network::kFirstGameMessage, [&](Network::PlayerId, Network::NetReader&) { ++heard; });
		ASSERT_TRUE(till(host, client, [&] { return client.joined() && host.players().size() == 2; }));
		EXPECT_LT(client.silentFor(Network::kHostPlayer), 1.f);
		session.way.cut(true);
		client.sendToHost(Network::kFirstGameMessage, Network::Transport::Channel::Reliable, Network::NetWriter{});
		ASSERT_TRUE(till(host, client, [&] { return client.silentFor(Network::kHostPlayer) > 3.f; }));
		EXPECT_GT(host.silentFor(1), 2.f);
		EXPECT_EQ(client.session(), Session::On);
		EXPECT_EQ(heard, 0);
		session.way.cut(false);
		const auto back = std::chrono::steady_clock::now();
		EXPECT_TRUE(till(host, client, [&] { return heard == 1; }));
		EXPECT_LT(std::chrono::steady_clock::now() - back, 1200ms) << "sent again as soon as the other is heard, not when ENet next would";
		EXPECT_LT(client.silentFor(Network::kHostPlayer), 1.f);
	}

	// Silence longer than that: each takes the other for gone, the client looks for its host and, finding it, is told so and
	// no more: it is not a player there again by itself.
	TEST(NetworkSystem, AHostGoneWithoutAWordIsLostAndLookedFor) {
		Cuttable session;
		const auto host = session.host();
		const auto client = session.client();
		std::vector<Network::PlayerId> left;
		client->onLeft([&](Network::PlayerId player) { left.push_back(player); });
		int joins = 0;
		host->onJoined([&](Network::PlayerId player) { joins += player != Network::kHostPlayer; });
		ASSERT_TRUE(till(*host, *client, [&] { return client->joined() && host->players().size() == 2; }));
		session.way.cut(true);
		ASSERT_TRUE(till(*host, *client, [&] { return client->session() == Session::Lost && host->players().size() == 1; }));
		EXPECT_EQ(left, std::vector<Network::PlayerId>{ Network::kHostPlayer });
		aWhile(*host, *client);
		EXPECT_FALSE(client->hostBack());
		session.way.cut(false);
		ASSERT_TRUE(till(*host, *client, [&] { return client->hostBack(); }));
		aWhile(*host, *client);
		EXPECT_EQ(host->players().size(), 1u) << "asked whether it is there, not joined";
		EXPECT_EQ(joins, 1);
		EXPECT_EQ(client->session(), Session::Lost);
		// As the application does then: begun anew at the same address.
		const auto again = session.client();
		EXPECT_EQ(again->address(), "127.0.0.1:" + std::to_string(session.front));
		EXPECT_TRUE(till(*host, *again, [&] { return again->joined() && host->players().size() == 2; }));
	}

	TEST(NetworkSystem, AHostThatEndsTheSessionSaysSoAndIsNotLookedFor) {
		Cuttable session;
		auto host = session.host();
		const auto client = session.client();
		ASSERT_TRUE(till(*host, *client, [&] { return client->joined(); }));
		host = std::make_unique<Network::NetworkSystem>(hosting(anyPort())); // the old one closed, and somebody to step
		ASSERT_TRUE(till(*host, *client, [&] { return client->session() != Session::On; }));
		EXPECT_EQ(client->session(), Session::Over);
		host = session.host();
		for (int i = 0; i < 3; ++i) {
			aWhile(*host, *client);
		}
		EXPECT_FALSE(client->hostBack());
	}

	TEST(NetworkSystem, OnePutOutOfTheSessionIsToldItIsOver) {
		Cuttable session;
		const auto host = session.host();
		const auto client = session.client();
		ASSERT_TRUE(till(*host, *client, [&] { return client->joined() && host->players().size() == 2; }));
		host->drop(client->localPlayer());
		EXPECT_TRUE(till(*host, *client, [&] { return client->session() == Session::Over; }));
	}
}

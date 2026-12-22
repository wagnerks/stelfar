// Things one machine at a time moves and the others see move (networkModule/MovedThing.h), between machines that hand each
// other their messages at once: whose word the host takes, whom it reaches, and how the thing is shown elsewhere.
#include <cmath>
#include <vector>

#include <gtest/gtest.h>

#include "networkModule/MovedThing.h"

namespace SFE::EngineTests {
	namespace {
		using namespace SFE::Network;
		constexpr MessageType kMove = kFirstGameMessage + 1;
		constexpr PlayerId kAnna = 1;
		constexpr PlayerId kBoris = 2;

		// A thing on a line, and what lies in it.
		struct Along {
			float at = 0.f;
			std::vector<uint8_t> holds;

			void write(NetWriter& message) const {
				message.write(at).write(static_cast<uint8_t>(holds.size()));
				for (const auto one : holds) {
					message.write(one);
				}
			}
			static Along read(NetReader& message) {
				Along along;
				along.at = message.read<float>();
				along.holds.resize(message.read<uint8_t>());
				for (auto& one : along.holds) {
					one = message.read<uint8_t>();
				}
				return along;
			}
			static Along between(const Along& from, const Along& to, const float t) { return { from.at + (to.at - from.at) * t, to.holds }; }
			float farFrom(const Along& other) const { return std::abs(at - other.at); }
		};

		// Three machines playing together, the host's and two clients', with two things between them: a message sent is heard
		// at once. `mover` is who has each thing, as every machine knows by the application's own word.
		struct Session;
		struct Machine {
			Session* session = nullptr;
			PlayerId player = kHostPlayer;
			std::vector<MovedThing<Along>> things = std::vector<MovedThing<Along>>(2);
			int taken = 0;
			int refused = 0;

			bool authority() const { return player == kHostPlayer; }
			PlayerId localPlayer() const { return player; }
			double hostTime() const;
			void broadcast(MessageType type, Transport::Channel channel, const NetWriter& message, PlayerId except = kNoPlayer);
			void sendToHost(MessageType type, Transport::Channel channel, const NetWriter& message);
			void hear(PlayerId from, const NetWriter& message);
		};
		struct Session {
			double time = 10.0;
			std::vector<PlayerId> mover{ kNoPlayer, kNoPlayer };
			std::vector<Machine> machines;

			Session() {
				for (const auto player : { kHostPlayer, kAnna, kBoris }) {
					machines.push_back({ this, player });
				}
			}
			Machine& of(const PlayerId player) { return machines[player]; }
		};
		double Machine::hostTime() const { return session->time; }
		void Machine::broadcast(const MessageType type, const Transport::Channel channel, const NetWriter& message, const PlayerId except) {
			ASSERT_TRUE(authority()) << "only the host's words go to everybody";
			EXPECT_EQ(type, kMove);
			EXPECT_EQ(channel, Transport::Channel::Unreliable);
			for (auto& machine : session->machines) {
				if (machine.player != player && machine.player != except) {
					machine.hear(player, message);
				}
			}
		}
		void Machine::sendToHost(MessageType, Transport::Channel, const NetWriter& message) { session->of(kHostPlayer).hear(player, message); }
		void Machine::hear(const PlayerId from, const NetWriter& message) {
			NetReader reader(message.bytes().data(), message.size());
			const bool took = hearMove<Along>(*this, kMove, from, reader,
				[this](const int id) { return id < 2 ? std::optional(session->mover[static_cast<size_t>(id)]) : std::nullopt; },
				[this](const int id) -> auto& { return things[static_cast<size_t>(id)]; });
			++(took ? taken : refused);
		}
	}

	TEST(MovedThing, IsMovedByWhoHasItOrTheHostWhileNobodyDoes) {
		EXPECT_TRUE(movesHere(kNoPlayer, kHostPlayer, true));
		EXPECT_FALSE(movesHere(kNoPlayer, kAnna, false));
		EXPECT_TRUE(movesHere(kAnna, kAnna, false));
		EXPECT_FALSE(movesHere(kAnna, kBoris, false));
		EXPECT_FALSE(movesHere(kAnna, kHostPlayer, true)) << "the host moves nothing out of a player's hands";
	}

	// A client's own comes to the host and through it to the other client, with the moment it was so and what lies in it.
	TEST(MovedThing, AClientsWordReachesEverybodyThroughTheHost) {
		Session session;
		session.mover[1] = kAnna;
		sendMove(session.of(kAnna), kMove, 1, Along{ 3.f, { 7, 9 } });
		for (const auto player : { kHostPlayer, kBoris }) {
			const auto& thing = session.of(player).things[1];
			EXPECT_TRUE(thing.known()) << player;
			EXPECT_EQ(thing.heardAt(), 10.0) << player;
			EXPECT_EQ(thing.where().at, 3.f) << player;
			EXPECT_EQ(thing.where().holds, (std::vector<uint8_t>{ 7, 9 })) << player;
		}
		EXPECT_FALSE(session.of(kAnna).things[1].known()) << "her own word came back to her";
		EXPECT_FALSE(session.of(kBoris).things[0].known()) << "taken for another thing";
	}

	TEST(MovedThing, TheHostsWordReachesEveryClient) {
		Session session;
		sendMove(session.of(kHostPlayer), kMove, 0, Along{ -2.f });
		EXPECT_EQ(session.of(kAnna).things[0].where().at, -2.f);
		EXPECT_EQ(session.of(kBoris).things[0].where().at, -2.f);
	}

	// The host takes a thing's motion from its mover alone: one said after letting it go, or by a player who never had it, or
	// of a thing there is none of, goes no further.
	TEST(MovedThing, TheHostTakesNobodyElsesWord) {
		Session session;
		session.mover[0] = kAnna;
		sendMove(session.of(kBoris), kMove, 0, Along{ 50.f });
		sendMove(session.of(kAnna), kMove, 1, Along{ 50.f }); // the host's to move
		sendMove(session.of(kAnna), kMove, 9, Along{ 50.f });
		EXPECT_EQ(session.of(kHostPlayer).refused, 3);
		for (auto& machine : session.machines) {
			EXPECT_EQ(machine.taken, 0) << machine.player;
			EXPECT_FALSE(machine.things[0].known() || machine.things[1].known()) << machine.player;
		}
	}

	// A message cut short is dropped, not read as a thing at 0.
	TEST(MovedThing, AMessageCutShortMovesNothing) {
		Session session;
		session.mover[0] = kAnna;
		NetWriter message;
		message.write(uint8_t{ 0 }).write(10.0);
		session.of(kHostPlayer).hear(kAnna, message);
		EXPECT_EQ(session.of(kHostPlayer).refused, 1);
		EXPECT_FALSE(session.of(kHostPlayer).things[0].known());
	}

	// Shown between what its mover said, evenly.
	TEST(MovedThing, IsPlayedBackBetweenWhatItsMoverSaid) {
		MovedThing<Along> thing;
		thing.heard(1.0, { 0.f, { 1 } });
		thing.heard(1.1, { 1.f, { 1, 2 } });
		Along shown{ 40.f };
		EXPECT_TRUE(thing.follow(1.025, 0.f, shown));
		EXPECT_NEAR(shown.at, 0.25f, 1e-4f);
		EXPECT_EQ(shown.holds.size(), 2u);
		EXPECT_TRUE(thing.follow(1.05, 0.f, shown));
		EXPECT_NEAR(shown.at, 0.5f, 1e-4f);
	}

	// Its mover gone quiet (it stands still and is not told of, or the line is cut), it comes to where it was last told to
	// be: closing in, not at a jump, where that is near; put there at once where it is far off.
	TEST(MovedThing, IsBroughtToWhereItWasToldToBeOnceItsMoverIsQuiet) {
		MovedThing<Along> thing;
		thing.heard(1.0, { 5.f });
		Along shown{ 4.2f };
		float was = shown.at;
		for (int i = 0; i < 60; ++i) {
			EXPECT_FALSE(thing.follow(2.0 + i / 60.0, 1.f / 60.f, shown));
			EXPECT_GE(shown.at, was);
			EXPECT_LE(shown.at, 5.f);
			EXPECT_LT(shown.at - was, 0.2f) << "jumped";
			was = shown.at;
		}
		EXPECT_NEAR(shown.at, 5.f, 1e-3f);
		thing.told({ 20.f });
		EXPECT_FALSE(thing.follow(3.0, 1.f / 60.f, shown));
		EXPECT_EQ(shown.at, 20.f);
	}

	// An older word that comes after a newer one does not take the thing back.
	TEST(MovedThing, AWordOutOfOrderDoesNotTakeItBack) {
		MovedThing<Along> thing;
		thing.heard(1.1, { 2.f });
		thing.heard(1.0, { 1.f });
		EXPECT_EQ(thing.where().at, 2.f);
		EXPECT_EQ(thing.heardAt(), 1.1);
		Along shown;
		EXPECT_TRUE(thing.follow(1.05, 0.f, shown));
		EXPECT_NEAR(shown.at, 1.5f, 1e-4f) << "it is shown through what it was then all the same";
	}

	// Let go of here and not yet spoken for by whoever moves it now, it stays where it was.
	TEST(MovedThing, GivenOverItStaysUntilItsNewMoverSpeaks) {
		MovedThing<Along> thing;
		thing.told({ 0.f });
		Along shown{ 8.f };
		thing.here(shown);
		EXPECT_FALSE(thing.follow(5.0, 1.f / 60.f, shown));
		EXPECT_EQ(shown.at, 8.f);
		thing.heard(5.05, { 8.5f });
		EXPECT_TRUE(thing.follow(5.05, 1.f / 60.f, shown));
		EXPECT_EQ(shown.at, 8.5f);
	}
}

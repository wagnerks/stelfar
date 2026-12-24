#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

#include "NetBuffer.h"
#include "NetworkSettings.h"
#include "Transport.h"
#include "systemsModule/SystemBase.h"

namespace SFE::Network {
	using PlayerId = uint16_t;
	constexpr PlayerId kHostPlayer = 0;
	constexpr PlayerId kNoPlayer = 0xFFFF;

	// A message's kind: the first two bytes of every message. Below kFirstGameMessage they are the session's own.
	using MessageType = uint16_t;
	constexpr MessageType kFirstGameMessage = 32;

	// Online play: a session of players, one of them the host, and messages between them. The host is the authority
	// over the shared world; each player is a number the host hands out as they join (the host itself is 0). A client
	// talks to the host alone: what the others should hear, the host passes on. With the default Settings it plays
	// offline, as the one player 0, the host of nobody.
	//
	// A client is let in once it says it is up: joining by a transport that keeps itself (Transport), it is there long
	// before its world is. Till a host answers it knocks, every Settings::knockEvery seconds, whichever of them was begun
	// first. A host silent for Settings::goneAfter is lost, and is knocked for the same way (session, hostBack).
	//
	// Main thread. Messages that arrived are handed to their handlers at the start of each frame (this system runs
	// first); what is sent during the frame goes out at the start of the next.
	class NetworkSystem : public ecss::System {
	public:
		using Channel = Transport::Channel;
		using Handler = std::function<void(PlayerId from, NetReader& message)>;
		using PlayerHandler = std::function<void(PlayerId player)>;

		explicit NetworkSystem(const Settings& settings);
		~NetworkSystem() override;

		void update(float dt) override;

		Role role() const { return mSettings.role; }
		// The host, or playing alone: whoever decides what happens in the shared world.
		bool authority() const { return mSettings.role != Role::Client; }
		bool online() const { return mSettings.role != Role::Offline; }
		// Whether this client has joined yet (always, for the host and offline).
		bool joined() const { return mLocalPlayer != kNoPlayer; }
		// How it is with a client's session: going on (or not joined yet; the host's and offline always so); lost, the host
		// gone without a word; over, the host having ended it or put this one out of it. Once lost or over it is so for good.
		enum class Session : uint8_t { On, Lost, Over };
		Session session() const { return mSession; }
		// Lost, and the host answers again. This client is not in: what has changed since was never told here, and the world
		// this machine has is no longer the host's. Whoever joins now begins with the world made anew: the application says
		// how -- a new run with the address() is one way.
		bool hostBack() const { return mHostBack; }
		// The host's a client joins, as --connect takes it.
		std::string address() const { return mSettings.address + ":" + std::to_string(mSettings.port); }
		PlayerId localPlayer() const { return mLocalPlayer; }
		// Everyone in the session, this player too.
		const std::vector<PlayerId>& players() const { return mPlayers; }
		// The host's clock, in Engine::clockSeconds() seconds, as this machine best knows it: what a state sent by the
		// host is stamped with, and what a client plays it back against.
		double hostTime() const;
		// Whether hostTime is the host's clock yet: a client knows it from its first ping back.
		bool clockSynced() const { return mSettings.role != Role::Client || mClockKnown; }
		// The shared world as this machine made it for itself, by what it came to (a hash of it; 0: not told). Each machine
		// makes its own and only what changes after is sent: where a client's is not the host's -- another version of the
		// application, or of its content -- the same things have other numbers and places on the two, and it is said.
		void setWorld(uint64_t world);
		// Whether this client's world is known to be another than the host's.
		bool worldsDiffer() const { return mSettings.role == Role::Client && mWorld != 0 && mHostWorld != 0 && mWorld != mHostWorld; }
		// Seconds there and back to the host, or to a player for the host.
		float roundTrip(PlayerId player = kHostPlayer) const;
		// The host's: seconds since anything came from `player` (Transport::silentFor); nought for itself. A client's: since
		// anything came from the host, whoever is asked about.
		float silentFor(PlayerId player) const;
		// The host's: `player` out of the session at once, as if they had left: one who is gone and not known to be yet.
		void drop(PlayerId player);
		// Bytes a second sent and received, all players together, over the last second.
		struct Traffic {
			uint32_t sent = 0;
			uint32_t received = 0;
		};
		Traffic traffic() const { return mTraffic; }
		// A worse network than the real one, from now on (SimulatedTransport); Settings::conditions to start with.
		void setConditions(const Conditions& conditions);
		const Conditions& conditions() const { return mSettings.conditions; }

		// The one handler for a kind of message (a game's are kFirstGameMessage and up).
		void on(MessageType type, Handler handler);
		// Called as a player joins, and as one leaves: for a client, once for each player already there when it joins
		// (itself included), and for the host, once for itself as the session starts.
		void onJoined(PlayerHandler handler) { mJoined.push_back(std::move(handler)); }
		void onLeft(PlayerHandler handler) { mLeft.push_back(std::move(handler)); }

		// To the host, from a client. The host sending to itself hands the message to the handler at once.
		void sendToHost(MessageType type, Channel channel, const NetWriter& message);
		// To one player, from the host.
		void sendTo(PlayerId player, MessageType type, Channel channel, const NetWriter& message);
		// To every player but `except` (and never to the host itself), from the host.
		void broadcast(MessageType type, Channel channel, const NetWriter& message, PlayerId except = kNoPlayer);

	private:
		void handle(Transport::Event& event);
		void handleAsHost(const Transport::Event& event);
		void handleAsClient(const Transport::Event& event);
		// A client's: the host tried anew, where none has answered and it is time to.
		void knock();
		// The host's: whoever is on `peer` made a player.
		void letIn(Transport::Peer peer);
		void dispatch(PlayerId from, const uint8_t* data, size_t size, double came);
		void addPlayer(PlayerId player);
		void removePlayer(PlayerId player);
		// The host's: `player` left, the others told.
		void letGo(PlayerId player);
		std::vector<uint8_t> pack(MessageType type, const NetWriter& message) const;

		std::unique_ptr<Transport> makeTransport();

		Settings mSettings;
		std::unique_ptr<Transport> mTransport;
		class SimulatedTransport* mSimulated = nullptr; // mTransport, which wraps the real one
		std::vector<Transport::Event> mEvents;
		std::unordered_map<MessageType, Handler> mHandlers;
		std::vector<PlayerHandler> mJoined;
		std::vector<PlayerHandler> mLeft;
		bool mStarted = false; // the host's own join has been announced
		void compareWorlds() const;
		uint64_t mWorld = 0;     // setWorld's
		uint64_t mHostWorld = 0; // a client's: the host's, once told

		PlayerId mLocalPlayer = kNoPlayer;
		std::vector<PlayerId> mPlayers;
		// The host's: which transport peer each player is, and back.
		std::unordered_map<Transport::Peer, PlayerId> mPlayerOfPeer;
		std::unordered_map<PlayerId, Transport::Peer> mPeerOfPlayer;

		// Bytes counted this second, and the last whole second's.
		Traffic mCounting;
		Traffic mTraffic;
		double mTrafficSecond = 0.0;

		// A client's: the host's clock less this one's, eased towards each ping's measure. Asked on other threads too (a
		// physics step stamps what it sends).
		std::atomic<double> mClockOffset = 0.0;
		std::atomic<bool> mClockKnown = false;
		double mNextPing = 0.0;

		// A client's session.
		Session mSession = Session::On;
		bool mAnswered = false;    // by the host, the present transport
		bool mHostBack = false;
		std::string mHostAt;       // where it was when it last answered, in numbers: knocked for there, no name looked up again
		double mNextKnock = 0.0;
	};
}

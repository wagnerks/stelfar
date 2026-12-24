#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

#include "NetBuffer.h"
#include "NetworkSystem.h"
#include "StateBuffer.h"
#include "mathModule/Easing.h"

// Things one machine at a time moves and every other one sees move: a cart in somebody's hands, a car with its driver.
// Its mover is the player who has it, or the host while nobody does; which player that is, is the application's own word
// (sent reliably, its own message). The mover says how the thing goes kMovesEvery (sendMove); the host takes that from its
// mover alone and passes it on (hearMove); the rest play it back a little late, as late as that player is shown to them
// (MovedThing::follow).
//
// How a thing goes is the application's `State`:
//   void write(NetWriter&) const;  static State read(NetReader&);
//   static State between(const State& from, const State& to, float t);  float farFrom(const State& other) const; // metres
// `Line` is what messages go through: NetworkSystem, or a test's own.
namespace SFE::Network {
	// How often a mover says how its things go, seconds.
	constexpr float kMovesEvery = 1.f / 30.f;

	// Whether the machine of `local` (`host`: the host's, or one playing alone) moves what `mover` has.
	inline bool movesHere(const PlayerId mover, const PlayerId local, const bool host) {
		return mover == kNoPlayer ? host : mover == local;
	}

	// What happened on this machine, to all the others: the host's to each of them, a client's to the host, which passes it
	// on (passOn).
	template <typename Line>
	void tellOthers(Line& line, const MessageType type, const Transport::Channel channel, const NetWriter& message) {
		if (line.authority()) {
			line.broadcast(type, channel, message);
		}
		else {
			line.sendToHost(type, channel, message);
		}
	}
	// What `from` told of so, on to the rest, where this machine is the host's.
	template <typename Line>
	void passOn(Line& line, const MessageType type, const Transport::Channel channel, const NetWriter& message, const PlayerId from) {
		if (line.authority()) {
			line.broadcast(type, channel, message, from);
		}
	}

	// One thing as a machine that does not move it knows it.
	template <typename State>
	class MovedThing {
	public:
		// Moved here, it goes so: given over to another, it stays where it was until they say otherwise. Every frame it is.
		void here(const State& state) { mTold = state; }
		// The host's own word of where it is.
		void told(const State& state) {
			mTold = state;
			mKnown = true;
		}
		// Its mover's, as it went at `at` (the host's clock).
		void heard(const double at, const State& state) {
			mPlayback.push(at, state);
			if (at >= mHeard) {
				told(state);
				mHeard = at;
			}
		}

		// `shown`, as last shown, brought to how it goes at `at` (the host's clock), `seconds` on: played back between what
		// its mover said, true; or, while that one says nothing new, put where it was last told to be if that is far off and
		// eased there if not, false.
		bool follow(const double at, const float seconds, State& shown) {
			if (mHeard > at - kStale && mPlayback.sample(at, shown, State::between)) {
				return true;
			}
			shown = mTold.farFrom(shown) > kLeap ? mTold : State::between(shown, mTold, Math::eased(kFollows, seconds));
			return false;
		}

		// Where it was last told to be, and whether another machine has said so yet; when its mover's newest word is of.
		const State& where() const { return mTold; }
		bool known() const { return mKnown; }
		double heardAt() const { return mHeard; }

	private:
		// Its mover's newest word this much older than the moment shown, seconds, it says nothing new.
		static constexpr double kStale = 0.25;
		// Further than this from where it is told to be, metres, it is put there; nearer, it closes in so much a second.
		static constexpr float kLeap = 1.f;
		static constexpr float kFollows = 12.f;

		State mTold{};
		bool mKnown = false;
		StateBuffer<State> mPlayback;
		double mHeard = -1e9;
	};

	// How thing `id` goes now, from the machine that moves it.
	template <typename Line, typename State>
	void sendMove(Line& line, const MessageType type, const int id, const State& state) {
		NetWriter message;
		message.write(static_cast<uint8_t>(id)).write(line.hostTime());
		state.write(message);
		tellOthers(line, type, Transport::Channel::Unreliable, message);
	}

	// That message as it comes from `from`. `moverOf(id)`: who has the thing (kNoPlayer nobody), nothing where there is no
	// such thing; `thingOf(id)`: its MovedThing. Whether it was taken: the host takes none but the mover's.
	template <typename State, typename Line, typename MoverOf, typename ThingOf>
	bool hearMove(Line& line, const MessageType type, const PlayerId from, NetReader& message, MoverOf&& moverOf, ThingOf&& thingOf) {
		const int id = message.template read<uint8_t>();
		const auto at = message.template read<double>();
		const auto state = State::read(message);
		const std::optional<PlayerId> mover = message.ok() ? moverOf(id) : std::nullopt;
		if (!mover || (line.authority() && *mover != from)) {
			return false;
		}
		if (line.authority()) {
			NetWriter on;
			on.write(static_cast<uint8_t>(id)).write(at);
			state.write(on);
			passOn(line, type, Transport::Channel::Unreliable, on, from);
		}
		if (!movesHere(*mover, line.localPlayer(), line.authority())) {
			thingOf(id).heard(at, state);
		}
		return true;
	}
}

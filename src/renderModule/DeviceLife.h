#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Every part of the engine or of an application that keeps something on the graphics device can let all of it go and
// make it again, the world going on as it was: the device then moves to another backend between two frames, or is made
// anew, with nothing of the old one carried over. A part joins as it first makes something there and leaves as it
// goes; until then end and begin are its to keep true:
// - end lets go of everything it has on the device -- each handle it holds, those it shares with nothing else made
//   again -- and keeps all it needs to make it again: what the world, its assets on disk and their cache hold;
// - begin makes it again from those, as on the device that is there now -- what that device can and cannot do decided
//   again, as at the start --, and to the same use: whatever else holds the part (the world's components, its users)
//   finds it as before.
// Between endAll and beginAll the device holds nothing of any part: the RHI's front checks it (RhiSwitch::live) and
// names what was left, and the device is not changed while anything is. Both run on the device's thread with the device idle, the frame between two of them: the
// main thread while Engine moves the device (Render::DeviceThread stopped).
namespace SFE::Render::DeviceLife {
	// What a part makes of: the assets first -- textures, meshes, fonts, tables worked out once --, then the systems that
	// draw with them, the renderer and an application's own. Begun by layer, in the order joined within one; ended the
	// other way round.
	enum class Layer : uint8_t { Assets, Systems };

	// `name` says it in the engine's log and in what Engine says of a move. The id to leave by.
	uint64_t join(std::string name, Layer layer, std::function<void()> end, std::function<void()> begin);
	void leave(uint64_t id);

	// Every part let go of the device, the last joined of the last layer first.
	void endAll();
	// Every part made again on the device there is now, the first joined of the first layer first.
	void beginAll();
	// Whether the parts are ended (between endAll and beginAll): a part joining meanwhile makes nothing till beginAll.
	bool ended();
	// The parts joined, in the order they begin.
	std::vector<std::string> names();

	// What a part's end and begin took at the last change, and the process's private memory each left behind, summed over
	// every change since the start: a part whose sum grows by the same at each change keeps something on the CPU it
	// made again without letting the old go (the device's own holdings are RhiSwitch::live's).
	struct Cost {
		std::string name;
		double endSeconds = 0.0;
		double beginSeconds = 0.0;
		int64_t endBytes = 0;   // private memory after its end less before, at the last change
		int64_t beginBytes = 0; // after its begin less before, at the last change
		int64_t bytesSoFar = 0; // end and begin together, every change since the start
		uint32_t changes = 0;
	};
	// In the order they begin.
	std::vector<Cost> costs();

	// A part joined for as long as this lives: a member of the part, made where the part first makes something on the
	// device and gone with it.
	class Membership {
	public:
		Membership() = default;
		Membership(std::string name, Layer layer, std::function<void()> end, std::function<void()> begin)
			: mId(join(std::move(name), layer, std::move(end), std::move(begin))) {}
		Membership(const Membership&) = delete;
		Membership& operator=(const Membership&) = delete;
		Membership(Membership&& other) noexcept : mId(other.mId) { other.mId = 0; }
		Membership& operator=(Membership&& other) noexcept {
			if (this != &other) {
				leave(mId);
				mId = other.mId;
				other.mId = 0;
			}
			return *this;
		}
		~Membership() { leave(mId); }
		bool joined() const { return mId != 0; }

	private:
		uint64_t mId = 0;
	};
}

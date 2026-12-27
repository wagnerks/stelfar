#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace SFE::Render {
	// Things on the device that are there only while something uses them: a T -- a handle held (Held), a struct of them --
	// made the first time it is asked for and let go of once nothing has asked for it for a while (Params Memory/idleSeconds),
	// then made again by the next to ask. What every frame needs is held plainly (Held), and that says it is always there; the
	// rest is held so: a picture an effect draws into while there is something of it to draw, a workshop's targets, what a
	// screen nobody looks at shows.
	//
	//     WhileUsed<Field> mField{ "Liquid's field" };
	//     ...
	//     if (nothingToDraw) return;                                    // unused this frame
	//     const auto& field = mField.use([&] { return makeField(); });
	//
	// What use() gives is good for that frame: kept nowhere past it (a frame's key, a descriptor set not written again).
	// Device's thread but for its making and its end.
	class IdleKept {
	public:
		IdleKept(const IdleKept&) = delete;
		IdleKept& operator=(const IdleKept&) = delete;

		// Every one that is made and was not used for Params Memory/idleSeconds let go of; how many. `now`: seconds on a clock
		// that only goes forward, by which what is used from here on is used. Once a frame, before its passes (RenderSystem).
		static size_t sweep(double now);

		struct Seen {
			std::string name;
			bool made = false;
			double idle = 0.0; // seconds since it was last used, as of the last sweep
		};
		// Every one there is, in no order.
		static std::vector<Seen> all();

	protected:
		explicit IdleKept(std::string name);
		virtual ~IdleKept();
		void used();
		virtual bool made() const = 0;
		virtual void letGoOf() = 0;

	private:
		std::string mName;
		double mUsed = 0.0;
	};

	template <typename T>
	class WhileUsed final : public IdleKept {
	public:
		explicit WhileUsed(std::string name) : IdleKept(std::move(name)) {}

		// The thing, made by `make` if it is not there, and used now.
		template <typename Make>
			requires std::is_invocable_r_v<T, Make&>
		T& use(Make&& make) {
			used();
			if (!mThing) {
				mThing.emplace(make());
			}
			return *mThing;
		}
		// The thing if it is there: not a use of it.
		const T* get() const { return mThing ? &*mThing : nullptr; }
		// Let go of now: the next to ask has it made anew (at another size).
		void reset() { mThing.reset(); }

	private:
		bool made() const override { return mThing.has_value(); }
		void letGoOf() override { mThing.reset(); }
		std::optional<T> mThing;
	};
}

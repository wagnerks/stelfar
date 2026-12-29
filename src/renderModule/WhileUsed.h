#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// The rule of what is on the device: nothing stays there unused. What must says why, as it is made (TextureDesc::always,
	// BufferDesc::always) -- what every frame reads, what is told nowhere else; the rest is held by one of these. What was
	// made with neither is an error the engine says by name (madeForGoodUnsaid).
	//
	// Things on the device that are there only while something uses them: a T -- a handle held (Held), a struct of them --
	// made the first time it is asked for and let go of once nothing has asked for it for a while (Params Memory/idleSeconds),
	// then made again by the next to ask: a picture an effect draws into while there is something of it to draw, a workshop's
	// targets, what a screen nobody looks at shows, the lists of a lamp's view.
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
			uint32_t count = 0; // of that name
			uint32_t made = 0;  // of them on the device
			double idle = 0.0;  // seconds since one of those was last used, as of the last sweep
		};
		// All there are, by name.
		static std::vector<Seen> all();
		// Params Memory/idleSeconds, for what keeps the rule by itself: a part of a thing let go of, not the whole.
		static double idleSeconds();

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

	// Those of the device's textures and buffers (RenderHardwareInterface::textureGroups, bufferGroups) made neither with a reason to stay nor to be let go of when idle, by name; those of a
	// name that take less than 64 KiB together are left out, no device missing that.
	std::vector<std::string> madeForGoodUnsaid(const std::vector<RenderHardwareInterface::TextureGroup>& textures,
		const std::vector<RenderHardwareInterface::BufferGroup>& buffers);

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
				const ReleasedWhenIdle released; // what it makes on the device says it is not there for good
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

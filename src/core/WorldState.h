#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace SFE {
	// The world's, though no system or component holds it: what a file keeps in variables of its own of the world that
	// runs -- how a jump goes, what was said of the last grip, a list of what flies. A world taken down for another
	// (core/Scenes.h) takes its systems and entities with it; these are put back here, each to what it was as the program
	// started, so the next world begins as the first did. Said once, beside the variables and after them:
	//
	//     float gLean = 0.f;
	//     std::unordered_map<uint64_t, Stride> gStrides;
	//     const SFE::WorldState kOfTheWorld(gLean, gStrides);
	//
	// or right after a function's own static, as `static const SFE::WorldState ofTheWorld(shown);`. What cannot be put
	// back as a value (a count others compare with, a buffer of the device) is put back by a call: WorldState::by.
	//
	// What is not the world's is not named here: what is read of a file or worked out of a model, and kept by it, holds in
	// every world; the numbers (Params) and what a run was asked for are the run's.
	//
	// A mutex is not named: nothing runs beside the world as it is taken down, so none is held.
	class WorldState {
	public:
		template <class... T>
			requires(sizeof...(T) > 0)
		explicit WorldState(T&... values) {
			(add(&values, putBack(values)), ...);
		}
		// `back` called as a world has been taken down. The one kept for the call lives as long as the program.
		static WorldState by(std::function<void()> back) {
			WorldState state;
			add(nullptr, std::move(back));
			return state;
		}

		// All of it put back, in the order it was named. The main thread, with no system there and no task running
		// (Engine::remakeWorld).
		static void reset();
		// How many are named.
		static size_t count();

	private:
		// Whether a T can be copied, what it holds with it: a list of what cannot be says of itself that it can.
		template <class T>
		struct Copies : std::bool_constant<std::is_copy_constructible_v<T> && std::is_copy_assignable_v<T>> {};
		template <class A, class B>
		struct Copies<std::pair<A, B>> : std::bool_constant<Copies<std::remove_const_t<A>>::value && Copies<B>::value> {};
		template <class T>
			requires requires { typename T::value_type; typename T::iterator; }
		struct Copies<T> : Copies<typename T::value_type> {};

		WorldState() = default;
		// `at` named again (a patched file's variables are the program's own, HotPatch) keeps what it was first named with.
		static void add(const void* at, std::function<void()> back);

		template <class T>
		static void again(T& value) {
			std::destroy_at(&value);
			::new (static_cast<void*>(&value)) T{};
		}
		template <class T>
		static std::function<void()> putBack(std::atomic<T>& value) {
			return [&value, was = value.load()] { value.store(was); };
		}
		template <class T, size_t N>
		static std::function<void()> putBack(std::array<T, N>& values) {
			return putAllBack(values.data(), N);
		}
		template <class T, size_t N>
		static std::function<void()> putBack(T (&values)[N]) {
			return putAllBack(&values[0], N);
		}
		// As it was: a copy kept, where it can be copied; else made anew, as its type makes it.
		template <class T>
		static std::function<void()> putBack(T& value) {
			if constexpr (Copies<T>::value) {
				return [&value, was = std::make_shared<const T>(value)] { value = *was; };
			}
			else {
				return [&value] { again(value); };
			}
		}
		template <class T>
		static std::function<void()> putAllBack(T* first, const size_t count) {
			std::vector<std::function<void()>> each;
			each.reserve(count);
			for (size_t i = 0; i < count; ++i) {
				each.push_back(putBack(first[i]));
			}
			return [each = std::move(each)] {
				for (const auto& one : each) {
					one();
				}
			};
		}
	};
}

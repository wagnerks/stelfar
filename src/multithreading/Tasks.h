#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

// The engine's one set of workers, a thread for each core but the main one, and everything run on them: tasks of three
// priorities, a task that starts once others are over, a loop spread over the workers, and tasks queued for a thread
// of the engine's own (the main thread's, the device's). No lock is taken on the way: each worker keeps the
// tasks it makes in a queue of its own that the others take from when theirs are empty (Chase-Lev), tasks made on other
// threads go through a queue per priority (Vyukov's ring), and an idle worker sleeps on a counter bumped only while one
// sleeps. A thread waiting for a task runs others meanwhile, so a task may wait for another of the same workers.
namespace SFE::Tasks {
	// Which work a worker takes first.
	enum class Priority : uint8_t {
		// What a frame or a step waits for: its draws recorded in parts, poses, physics' step, a loop the caller waits on.
		High,
		// Work nothing waits on but that is wanted soon: the systems' asynchronous updates, a step's side work.
		Normal,
		// Work that may take long: loading, bakes, saves. It never takes every worker, so High work always finds one.
		Background,
	};
	inline constexpr size_t kPriorities = 3;

	// A thread of the engine's own that runs the tasks queued for it where it calls pump().
	enum class Thread : uint8_t {
		Main,   // the window's and the world's frame
		Render, // the device's: the frame drawn, and whatever else goes to the device (Render::DeviceThread)
	};
	inline constexpr size_t kThreads = 2;

	// A callable run once: kept in the task itself up to kInline bytes, so a task that captures a few pointers costs no
	// allocation; in the heap past that.
	class Work {
	public:
		static constexpr size_t kInline = 48;

		Work() noexcept = default;
		template <class F, class = std::enable_if_t<!std::is_same_v<std::decay_t<F>, Work>>>
		Work(F&& f) {
			using Fn = std::decay_t<F>;
			if constexpr (sizeof(Fn) <= kInline && alignof(Fn) <= alignof(std::max_align_t) && std::is_nothrow_move_constructible_v<Fn>) {
				::new (static_cast<void*>(mStorage)) Fn(std::forward<F>(f));
				mOps = &kInlineOps<Fn>;
			}
			else {
				*reinterpret_cast<Fn**>(mStorage) = new Fn(std::forward<F>(f));
				mOps = &kHeapOps<Fn>;
			}
		}
		Work(Work&& other) noexcept { take(other); }
		Work& operator=(Work&& other) noexcept {
			if (this != &other) {
				reset();
				take(other);
			}
			return *this;
		}
		Work(const Work&) = delete;
		Work& operator=(const Work&) = delete;
		~Work() { reset(); }

		explicit operator bool() const noexcept { return mOps != nullptr; }
		void operator()() { mOps->call(mStorage); }
		void reset() noexcept {
			if (mOps) {
				mOps->destroy(mStorage);
				mOps = nullptr;
			}
		}

	private:
		struct Ops {
			void (*call)(void*);
			void (*move)(void* to, void* from) noexcept; // `from` left destroyed
			void (*destroy)(void*) noexcept;
		};
		template <class Fn>
		static constexpr Ops kInlineOps{
			[](void* p) { (*static_cast<Fn*>(p))(); },
			[](void* to, void* from) noexcept {
				::new (to) Fn(std::move(*static_cast<Fn*>(from)));
				std::destroy_at(static_cast<Fn*>(from));
			},
			[](void* p) noexcept { std::destroy_at(static_cast<Fn*>(p)); },
		};
		template <class Fn>
		static constexpr Ops kHeapOps{
			[](void* p) { (**static_cast<Fn**>(p))(); },
			[](void* to, void* from) noexcept { *static_cast<Fn**>(to) = *static_cast<Fn**>(from); },
			[](void* p) noexcept { delete *static_cast<Fn**>(p); },
		};
		void take(Work& other) noexcept {
			if (other.mOps) {
				other.mOps->move(mStorage, other.mStorage);
				mOps = std::exchange(other.mOps, nullptr);
			}
		}

		alignas(std::max_align_t) unsigned char mStorage[kInline];
		const Ops* mOps = nullptr;
	};

	namespace Detail {
		struct Node;
		struct Access;
	}

	// A task's end, shared by its copies: whoever holds one may ask whether the task is over and wait for it.
	class Handle {
	public:
		Handle() noexcept = default;
		Handle(const Handle& other) noexcept;
		Handle(Handle&& other) noexcept : mNode(std::exchange(other.mNode, nullptr)) {}
		Handle& operator=(const Handle& other) noexcept;
		Handle& operator=(Handle&& other) noexcept;
		~Handle() { reset(); }

		// A task was made: the workers take none while they stop (stopping()).
		bool valid() const noexcept { return mNode != nullptr; }
		// The task is over; a handle of none is.
		bool ready() const noexcept;
		// Till the task is over. Meanwhile the thread runs other tasks of its priority or above -- a thread of the engine's
		// own (Thread) only High ones, and what was queued for it -- so a task may wait for another of the same workers.
		void wait() const;
		void reset() noexcept;

	private:
		friend struct Detail::Access;
		explicit Handle(Detail::Node* node) noexcept : mNode(node) {}
		Detail::Node* mNode = nullptr;
	};

	namespace Detail {
		template <class T>
		struct Result {
			std::optional<T> value;
			std::exception_ptr error;
		};
		template <>
		struct Result<void> {
			std::exception_ptr error;
		};
	}

	// A task's end and what it gave back (async), taken once by get(). As std::async's, one that goes (or is replaced)
	// while its task is not taken waits for the task first: what the task refers to stays there while it runs.
	template <class T>
	class Future {
	public:
		Future() = default;
		Future(Future&& other) noexcept = default;
		Future& operator=(Future&& other) noexcept {
			if (this != &other) {
				mHandle.wait();
				mHandle = std::move(other.mHandle);
				mResult = std::move(other.mResult);
			}
			return *this;
		}
		Future(const Future&) = delete;
		Future& operator=(const Future&) = delete;
		~Future() { mHandle.wait(); }

		bool valid() const noexcept { return mHandle.valid(); }
		bool ready() const noexcept { return mHandle.ready(); }
		void wait() const { mHandle.wait(); }
		const Handle& handle() const noexcept { return mHandle; }

		// What the task gave back, waited for: once, the future empty after. What it threw is thrown here.
		T get() {
			mHandle.wait();
			auto result = std::move(mResult);
			mHandle.reset();
			if (result->error) {
				std::rethrow_exception(result->error);
			}
			if constexpr (!std::is_void_v<T>) {
				return std::move(*result->value);
			}
		}

	private:
		friend struct Detail::Access;
		Handle mHandle;
		std::shared_ptr<Detail::Result<T>> mResult;
	};

	// Runs `work` on a worker. `label` names it to the profiler: a literal or a type's name, kept for good. While the
	// workers stop (shutdown), none is made: the handle is not valid().
	Handle run(Work work, Priority priority = Priority::Normal, const char* label = "Task");
	// The same, started once every one of `after` is over (one not valid() counts as over).
	Handle run(Work work, std::span<const Handle> after, Priority priority = Priority::Normal, const char* label = "Task");
	inline Handle run(Work work, std::initializer_list<Handle> after, Priority priority = Priority::Normal, const char* label = "Task") {
		return run(std::move(work), std::span<const Handle>(after.begin(), after.size()), priority, label);
	}

	namespace Detail {
		struct Access {
			static Node* node(const Handle& handle) noexcept { return handle.mNode; }
			// Takes over a reference the caller holds.
			static Handle handle(Node* node) noexcept { return Handle(node); }
			template <class T>
			static Future<T> future(Handle handle, std::shared_ptr<Result<T>> result) {
				Future<T> future;
				future.mHandle = std::move(handle);
				future.mResult = std::move(result);
				return future;
			}
		};
	}

	// Runs `f` on a worker and keeps what it gives back (or throws) for the future's get().
	template <class F>
	auto async(F&& f, Priority priority = Priority::Normal, const char* label = "Task") {
		using T = std::invoke_result_t<std::decay_t<F>&>;
		auto result = std::make_shared<Detail::Result<T>>();
		Handle handle = run([fn = std::forward<F>(f), result]() mutable {
			try {
				if constexpr (std::is_void_v<T>) {
					fn();
				}
				else {
					result->value.emplace(fn());
				}
			}
			catch (...) {
				result->error = std::current_exception();
			}
		}, priority, label);
		if (!handle.valid()) {
			result.reset();
		}
		return Detail::Access::future<T>(std::move(handle), std::move(result));
	}

	// What parallelFor calls for each piece of its range: (first, last), last not included. Refers to the callable it
	// is made from, which must outlive the call it is passed to.
	class RangeBody {
	public:
		template <class F, class = std::enable_if_t<!std::is_same_v<std::decay_t<F>, RangeBody>>>
		RangeBody(F&& f) noexcept
			: mObject(const_cast<void*>(static_cast<const void*>(std::addressof(f))))
			, mCall([](void* object, size_t first, size_t last) { (*static_cast<std::remove_reference_t<F>*>(object))(first, last); }) {}
		void operator()(size_t first, size_t last) const { mCall(mObject, first, last); }

	private:
		void* mObject;
		void (*mCall)(void*, size_t, size_t);
	};

	// body(first, last) over [0, count) in pieces of `grain` (0: a few for each worker), on the workers and the calling
	// thread at once; back when every piece is done. The pieces go at the calling task's priority, or High from outside
	// a task (the caller waits for them). What a piece throws is thrown here, the first of them.
	void parallelFor(size_t count, RangeBody body, size_t grain = 0, const char* label = "Parallel for");

	// f(i) for each i in [0, count), as parallelFor.
	template <class F>
	void forEach(size_t count, F&& f, size_t grain = 0, const char* label = "Parallel for") {
		parallelFor(count, [&f](size_t first, size_t last) {
			for (size_t i = first; i < last; ++i) {
				f(i);
			}
		}, grain, label);
	}

	// f(element) for each element of a random-access range, as parallelFor: in place of std::for_each(std::execution::par, ...).
	template <class It, class F, class = decltype(std::declval<It>() + 1)>
	void forEach(It begin, It end, F&& f, size_t grain = 0, const char* label = "Parallel for") {
		parallelFor(static_cast<size_t>(end - begin), [&f, begin](size_t first, size_t last) {
			for (size_t i = first; i < last; ++i) {
				f(begin[static_cast<std::ptrdiff_t>(i)]);
			}
		}, grain, label);
	}

	// Queues `work` for one of the engine's threads, run where it calls pump(): what only that thread may do (on the
	// render thread, what goes to the device). Not valid() while the workers stop.
	Handle runOn(Thread thread, Work work, const char* label = "Task");
	// The calling thread is `thread` from now on: pump() runs its queue, and its waits do too.
	void become(Thread thread);
	// Whether the calling thread is `thread`.
	bool is(Thread thread);
	// Runs what was queued for the calling thread (runOn); how many ran. Nothing on a thread that is none of them.
	size_t pump();
	// The calling thread (one of Thread) runs what is queued for it till `done` holds, asleep while there is nothing;
	// what is queued after `done` is set and before the return is run too. Whoever sets `done` wakes it (wake).
	void serve(const std::atomic<bool>& done);
	// `thread` woken where it sleeps in serve, to look at its queue and at what it serves till.
	void wake(Thread thread);

	// How many workers there are (started if they were not).
	unsigned workers();
	// Whether the calling thread is a worker.
	bool onWorker();
	// Starts the workers, `count` of them (0: one for each core but the calling thread's); nothing if they run already.
	// Any use starts them as well, with the default count.
	void start(unsigned count = 0);
	// Back once no task is queued, waiting for others or running, the calling thread meanwhile running its queue.
	void waitIdle();
	// The workers are being stopped: no task is made any more.
	bool stopping();
	// Stops taking tasks, runs every one made so far (the calling thread its queue, the main thread's when none has it),
	// and lets the workers go. A use after starts them again.
	void shutdown();
}

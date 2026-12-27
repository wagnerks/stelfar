#include "MeshPool.h"

#include <algorithm>
#include <thread>

#include "core/Engine.h"
#include "debugModule/Profiler.h"
#include "multithreading/Tasks.h"

namespace SFE {
	namespace {
		// The buffers' first lengths: 18 MiB of vertices, 4 MiB of indices.
		constexpr uint64_t kInitial[2] = { 1u << 18, 1u << 20 };
		// How much past half as much again as it is to hold a buffer is before it is laid again smaller: 4.5 MiB of vertices,
		// 1 MiB of indices.
		constexpr uint64_t kShrinkPast[2] = { 1u << 16, 1u << 18 };
		constexpr uint64_t kUnitBytes[2] = { MeshPool::kVertexBytes, MeshPool::kIndexBytes };
		constexpr uint64_t kNone = MeshStreaming::FreeRanges::kNone;
		constexpr size_t kStrides[VertexStreams::kCount] = { sizeof(VertexStreams::Place), sizeof(VertexStreams::Surface), sizeof(VertexStreams::Skin) };
	}

	bool MeshPool::takeWhole(const Units units, Place& at, const bool spare) {
		finish();
		uint64_t vertex = 0;
		uint64_t index = 0;
		if (!take(0, units.vertices, true, spare, vertex)) {
			return false;
		}
		if (!take(1, units.indices, true, spare, index)) {
			mFree[0].give(vertex, units.vertices);
			return false;
		}
		at = { static_cast<uint32_t>(vertex), static_cast<uint32_t>(index) };
		mWhole[0] += units.vertices;
		mWhole[1] += units.indices;
		return true;
	}

	bool MeshPool::takeRoots(const Units units, Place& at) {
		finish();
		uint64_t vertex = 0;
		uint64_t index = 0;
		if (!take(0, units.vertices, false, false, vertex)) {
			return false;
		}
		if (!take(1, units.indices, false, false, index)) {
			mFree[0].give(vertex, units.vertices);
			return false;
		}
		at = { static_cast<uint32_t>(vertex), static_cast<uint32_t>(index) };
		return true;
	}

	void MeshPool::unwritten(const Place at, const Units units) {
		mUnwritten[0] = { at.vertex, units.vertices };
		mUnwritten[1] = { at.index, units.indices };
	}

	uint32_t MeshPool::addPiece(const Place at, const Units held) {
		Piece piece;
		piece.at = at;
		piece.held = held;
		piece.movedOn = mFrame;
		mPieces.push_back(std::move(piece));
		return static_cast<uint32_t>(mPieces.size() - 1);
	}

	void MeshPool::reserve(const Units units) {
		finish();
		// Made that much larger at once where no free range is that long: what is about to be put up is known, none to spare.
		for (size_t b = 0; b < 2; ++b) {
			if (!made() || mFree[b].largest() < units[b]) {
				largerNow(b, units[b], false);
			}
		}
	}

	bool MeshPool::take(const size_t b, const uint64_t count, const bool first, const bool spare, uint64_t& at) {
		auto& free = mFree[b];
		const auto takeFree = [&] { return first ? free.takeFirst(count) : free.take(count); };
		if (made()) {
			at = takeFree();
			if (at != kNone) {
				return true;
			}
		}
		if (!largerNow(b, count, spare)) {
			return false;
		}
		at = takeFree();
		return at != kNone;
	}

	bool MeshPool::largerNow(const size_t b, const uint64_t count, const bool spare) {
		const uint64_t grown = grownTo(b, count, spare);
		// At the budget's bound, past it by as much as the ask needs at the end: what is put up cannot wait for a laying
		// again, which takes it back inside the bound once that fits (shrink).
		const uint64_t tail = mRoom[b] - mFree[b].endingAt(mRoom[b]) + count;
		if (grown == 0 || tail > UINT32_MAX) {
			return false;
		}
		std::array<uint64_t, 2> room = mRoom;
		room[b] = (std::max)({ grown, tail, mRoom[b] });
		// The other made at first, where neither is yet.
		if (!made()) {
			for (size_t other = 0; other < 2; ++other) {
				room[other] = (std::max)(room[other], kInitial[other]);
			}
		}
		larger(room, true);
		return true;
	}

	uint64_t MeshPool::grownTo(const size_t b, const uint64_t count, const bool spare) const {
		const auto& free = mFree[b];
		const uint64_t room = mRoom[b];
		// What is held up to the free range at its end, and the ask after it; a quarter to spare where models are put up a few
		// at a time.
		const uint64_t tail = room - free.endingAt(room) + count;
		// A quarter larger at least: each time is a copy of all it holds. Within its share of the budget, unless what it holds
		// and is asked for is past it.
		const uint64_t least = (std::max)({ room - free.free() + count, mPlanned[b], kInitial[b] });
		const uint64_t larger = (std::max)({ roomWanted(b, count), spare ? tail + tail / 4 : tail, room + room / 4, kInitial[b] });
		const uint64_t grown = (std::max)(least, (std::min)(larger, roomMost(b)));
		return grown > UINT32_MAX ? 0 : grown;
	}

	uint64_t MeshPool::roomMost(const size_t b) const {
		if (mBudget == UINT64_MAX) {
			return UINT64_MAX;
		}
		const uint64_t other = mRoom[1 - b] * kUnitBytes[1 - b];
		return mBudget > other ? (mBudget - other) / kUnitBytes[b] : 0;
	}

	uint64_t MeshPool::roomWanted(const size_t b, const uint64_t count) const {
		const uint64_t used = mRoom[b] - mFree[b].free();
		const uint64_t want = (std::max)(mPlanned[b], used + count);
		return want + want / 8;
	}

	void MeshPool::larger(const std::array<uint64_t, 2> room, const bool now) {
		auto remake = std::make_shared<Remake>();
		const std::array<bool, 2> had = { static_cast<bool>(mStreams[0]), static_cast<bool>(mIndices) };
		for (size_t b = 0; b < 2; ++b) {
			remake->anew[b] = !had[b] || room[b] > mRoom[b];
			remake->was[b] = mRoom[b];
			remake->room[b] = remake->anew[b] ? (std::max)(room[b], mRoom[b]) : mRoom[b];
		}
		if (!remake->anew[0] && !remake->anew[1]) {
			return;
		}
		if (now) {
			run(*remake);
			remake->state = Remake::kDone;
			put(*remake);
			return;
		}
		start(remake);
	}

	void MeshPool::lay(const std::array<bool, 2> anew, const std::array<uint64_t, 2> room, const std::array<uint64_t, 2> ask) {
		auto remake = std::make_shared<Remake>();
		remake->lay = true;
		remake->anew = anew;
		remake->was = mRoom;
		remake->room = room;
		remake->ask = ask;
		// What changes while it is worked out, as it is now: the free ranges and what was let go of, given back meanwhile.
		// Where the pieces lie does not (laying), read by the worker as it is.
		for (size_t b = 0; b < 2; ++b) {
			if (!anew[b]) {
				continue;
			}
			auto& known = remake->known[b];
			known.assign(mFree[b].ranges().begin(), mFree[b].ranges().end());
			for (const auto& retired : mRetired) {
				known.emplace_back(retired.at[b], retired.units[b]);
			}
		}
		start(remake);
	}

	bool MeshPool::remakeFor(const std::array<uint64_t, 2> count) {
		std::array<uint64_t, 2> room = mRoom;
		std::array<uint64_t, 2> ask{};
		bool lays = false;
		for (size_t b = 0; b < 2; ++b) {
			if (count[b] == 0) {
				continue;
			}
			const uint64_t grown = grownTo(b, count[b], false);
			if (grown == 0) {
				return false;
			}
			// At its share of the budget already, the ask lays it again as large as it is: what is free gathers at its end.
			if (grown > mRoom[b]) {
				room[b] = grown;
			}
			else {
				ask[b] = count[b];
				lays = true;
			}
		}
		if (lays) {
			lay({ room[0] != mRoom[0] || ask[0] > 0, room[1] != mRoom[1] || ask[1] > 0 }, room, ask);
		}
		else {
			larger(room, false);
		}
		return true;
	}

	void MeshPool::start(const std::shared_ptr<Remake>& remake) {
		mRemake = remake;
		const auto job = [this, remake] {
			int waiting = Remake::kWaiting;
			if (remake->state.compare_exchange_strong(waiting, Remake::kRunning)) {
				run(*remake);
				remake->state = Remake::kDone;
			}
		};
		if (!Tasks::run(job, Tasks::Priority::High, "Mesh pool made anew").valid()) {
			job();
		}
	}

	void MeshPool::run(Remake& remake) {
		if (remake.lay) {
			SFE_PROFILE_ZONE("Mesh pool laid out");
			remake.places.resize(mPieces.size());
			for (size_t id = 0; id < mPieces.size(); ++id) {
				remake.places[id] = mPieces[id].at;
			}
			for (size_t b = 0; b < 2; ++b) {
				if (!remake.anew[b]) {
					continue;
				}
				workOut(remake, b);
				const auto& ids = remake.laidPieces[b];
				for (size_t k = 0; k < ids.size(); ++k) {
					remake.places[ids[k]][b] = static_cast<uint32_t>(remake.laid[b].at[k]);
				}
				remake.room[b] = remake.laid[b].room;
			}
		}
		makeBuffers(remake);
		if (remake.lay && mOwner) {
			mOwner->prepare(remake);
		}
	}

	void MeshPool::makeBuffers(Remake& remake) {
		{
			SFE_PROFILE_ZONE("Mesh pool buffers made");
			auto* rhi = Engine::instance()->rhi();
			if (remake.anew[0]) {
				const char* names[VertexStreams::kCount] = { "MeshVaoRegistry places", "MeshVaoRegistry surfaces", "MeshVaoRegistry skins" };
				for (uint32_t stream = 0; stream < VertexStreams::kCount; ++stream) {
					Render::BufferDesc desc;
					// Read as words too, by a clustered group's vertex shader (sfe_vertex_input.glsl).
					desc.usage = Render::BufferUsage::Vertex | Render::BufferUsage::Storage;
					desc.cpuAccess = Render::CpuAccess::None;
					desc.size = (std::max)(remake.room[0], uint64_t{ 1 }) * kStrides[stream];
					desc.debugName = names[stream];
					desc.always = "every mesh lies in it, its room by the meshes streamed in";
					remake.streams[stream] = rhi->createBuffer(desc);
				}
			}
			if (remake.anew[1]) {
				Render::BufferDesc desc;
				desc.usage = Render::BufferUsage::Index;
				desc.cpuAccess = Render::CpuAccess::None;
				desc.size = (std::max)(remake.room[1], uint64_t{ 1 }) * kIndexBytes;
				desc.debugName = "MeshVaoRegistry shared EBO";
				desc.always = "every mesh lies in it, its room by the meshes streamed in";
				remake.indices = rhi->createBuffer(desc);
			}
		}
	}

	void MeshPool::letGoOfDevice() {
		finish();
		std::lock_guard lock(mWriteMutex);
		auto* rhi = Engine::instance()->rhi();
		// Each buffer once: the ones drawn from and those moved from may be the ones written.
		std::vector<uint32_t> gone;
		const auto letGo = [&](Render::BufferHandle& buffer) {
			if (buffer && std::find(gone.begin(), gone.end(), buffer.id) == gone.end()) {
				gone.push_back(buffer.id);
				rhi->destroyBuffer(buffer);
			}
			buffer = {};
		};
		for (auto& move : mMoves) {
			for (auto& stream : move.fromStreams) {
				letGo(stream);
			}
			for (auto& stream : move.toStreams) {
				letGo(stream);
			}
			letGo(move.fromIndices);
			letGo(move.toIndices);
		}
		for (auto* list : { &mMovedFrom, &mCopiedFrom }) {
			for (auto& buffer : *list) {
				letGo(buffer);
			}
			list->clear();
		}
		for (size_t stream = 0; stream < VertexStreams::kCount; ++stream) {
			letGo(mStreams[stream]);
			letGo(mBoundStreams[stream]);
		}
		letGo(mIndices);
		letGo(mBoundIndices);
		mMoves.clear();
		mSealed = false;
		mSealedMoves = 0;
		mSealedFrom = 0;
	}

	void MeshPool::makeOnDevice() {
		Remake remake;
		remake.anew = { mRoom[0] > 0, mRoom[1] > 0 };
		remake.room = mRoom;
		makeBuffers(remake);
		std::lock_guard lock(mWriteMutex);
		if (remake.anew[0]) {
			mStreams = remake.streams;
		}
		if (remake.anew[1]) {
			mIndices = remake.indices;
		}
		mBoundStreams = mStreams;
		mBoundIndices = mIndices;
	}

	void MeshPool::workOut(Remake& remake, const size_t b) const {
		// What lies in the buffer and goes with it: each piece -- what it holds, and the rest its growth writes, copied too
		// where it is written as it is put in place --, laid anew; and whatever is neither free, nor let go of (read by the
		// frames in flight from the old buffer alone), nor a piece -- what is held for good --, where it is.
		auto& known = remake.known[b];
		auto& ids = remake.laidPieces[b];
		std::vector<uint64_t> sizes;
		for (uint32_t id = 0; id < mPieces.size(); ++id) {
			const auto& piece = mPieces[id];
			uint64_t size = piece.held[b];
			if (piece.held[b] > 0) {
				known.emplace_back(piece.at[b], piece.held[b]);
			}
			if (piece.growth) {
				const auto& growth = *piece.growth;
				const uint64_t from = growth.from[b];
				// What it took: the whole of where it lies once made, where what it holds is moved there (or it holds none),
				// else the rest after what it holds.
				if (growth.moves[b] || from == 0) {
					known.emplace_back(growth.at[b], growth.to[b]);
				}
				else {
					known.emplace_back(growth.at[b] + from, growth.to[b] - from);
				}
				size = growth.to[b];
			}
			if (size > 0) {
				ids.push_back(id);
				sizes.push_back(size);
			}
		}
		std::sort(known.begin(), known.end());
		auto& fixed = remake.fixed[b];
		uint64_t reached = 0;
		for (const auto& [first, count] : known) {
			if (count == 0) {
				continue;
			}
			if (first > reached) {
				fixed.push_back({ reached, first - reached });
			}
			reached = (std::max)(reached, first + count);
		}
		if (reached < remake.was[b]) {
			fixed.push_back({ reached, remake.was[b] - reached });
		}
		remake.laid[b] = MeshStreaming::layAgain(fixed, sizes, remake.room[b], remake.ask[b]);
	}

	void MeshPool::put(Remake& remake) {
		SFE_PROFILE_ZONE("Mesh pool put in place");
		// No growth writes while the buffers are swapped: what one wrote before is copied, one that writes after writes where
		// it lies now.
		std::lock_guard lock(mWriteMutex);
		Move move;
		move.fromStreams = mStreams;
		move.toStreams = mStreams;
		move.fromIndices = mIndices;
		move.toIndices = mIndices;
		bool moving = false;
		for (size_t b = 0; b < 2; ++b) {
			if (!remake.anew[b]) {
				continue;
			}
			const bool had = b == 0 ? static_cast<bool>(mStreams[0]) : static_cast<bool>(mIndices);
			auto& runs = b == 0 ? move.vertices : move.indices;
			if (had) {
				if (remake.lay) {
					layRuns(remake, b, runs);
				}
				else {
					largerRuns(b, runs);
				}
				for (const auto& run : runs) {
					mMovedBytes += run.count * kUnitBytes[b];
				}
				if (b == 0) {
					mMovedFrom.insert(mMovedFrom.end(), mStreams.begin(), mStreams.end());
				}
				else {
					mMovedFrom.push_back(mIndices);
				}
				moving = true;
			}
			if (b == 0) {
				mStreams = remake.streams;
				move.toStreams = mStreams;
			}
			else {
				mIndices = remake.indices;
				move.toIndices = mIndices;
			}
			auto& free = mFree[b];
			if (remake.lay) {
				free = std::move(remake.laid[b].free);
				// What was let go of lies in the old buffer alone, read there by the frames in flight.
				for (auto& retired : mRetired) {
					retired.units[b] = 0;
				}
				mRetiredUnits[b] = 0;
			}
			else if (!had) {
				free = {};
				if (remake.room[b] > 0) {
					free.give(0, remake.room[b]);
				}
			}
			else if (remake.room[b] > mRoom[b]) {
				free.give(mRoom[b], remake.room[b] - mRoom[b]);
			}
			mRoom[b] = remake.room[b];
			mClearedBy[b] = 0;
			mWaitSince[b] = 0;
		}
		++mResized;
		if (remake.lay && mOwner) {
			mOwner->put(remake);
		}
		if (moving) {
			mMoves.push_back(std::move(move));
		}
	}

	void MeshPool::largerRuns(const size_t b, std::vector<Run>& runs) const {
		// Left out besides the free ranges: what was let go of, what is taken and written once all is, and each growth's part
		// not written yet, with the room its piece is copied to as it is made.
		std::vector<std::pair<uint64_t, uint64_t>> out;
		for (const auto& retired : mRetired) {
			if (retired.units[b] > 0) {
				out.emplace_back(retired.at[b], retired.units[b]);
			}
		}
		if (mUnwritten[b].count > 0) {
			out.emplace_back(mUnwritten[b].first, mUnwritten[b].count);
		}
		if (mGrowing > 0) {
			for (const auto& piece : mPieces) {
				if (!piece.growth) {
					continue;
				}
				const auto& growth = *piece.growth;
				const uint64_t from = growth.from[b];
				if (growth.moves[b] && from > 0) {
					out.emplace_back(growth.at[b], from);
				}
				if (!growth.written && growth.to[b] > from) {
					out.emplace_back(growth.at[b] + from, growth.to[b] - from);
				}
			}
		}
		std::sort(out.begin(), out.end());
		// Walked with the free ranges, both in order: what lies between is copied where it is.
		const auto& free = mFree[b].ranges();
		auto next = free.begin();
		size_t o = 0;
		uint64_t reached = 0;
		while (next != free.end() || o < out.size()) {
			std::pair<uint64_t, uint64_t> range;
			if (o >= out.size() || (next != free.end() && next->first < out[o].first)) {
				range = { next->first, next->second };
				++next;
			}
			else {
				range = out[o++];
			}
			if (range.first > reached) {
				runs.push_back({ reached, reached, range.first - reached });
			}
			reached = (std::max)(reached, range.first + range.second);
		}
		if (reached < mRoom[b]) {
			runs.push_back({ reached, reached, mRoom[b] - reached });
		}
	}

	void MeshPool::layRuns(Remake& remake, const size_t b, std::vector<Run>& runs) {
		// What stays where it is copied, but what was taken and is not written yet.
		const auto& unwritten = mUnwritten[b];
		for (const auto& range : remake.fixed[b]) {
			const uint64_t end = range.first + range.count;
			const uint64_t skipFrom = (std::clamp)(unwritten.first, range.first, end);
			const uint64_t skipTo = (std::clamp)(unwritten.first + unwritten.count, skipFrom, end);
			if (skipFrom > range.first) {
				runs.push_back({ range.first, range.first, skipFrom - range.first });
			}
			if (end > skipTo) {
				runs.push_back({ skipTo, skipTo, end - skipTo });
			}
		}
		const auto& ids = remake.laidPieces[b];
		const auto& laidAt = remake.laid[b].at;
		for (size_t k = 0; k < ids.size(); ++k) {
			auto& piece = mPieces[ids[k]];
			const uint64_t at = laidAt[k];
			if (piece.held[b] > 0) {
				runs.push_back({ piece.at[b], at, piece.held[b] });
			}
			if (piece.growth) {
				auto& growth = *piece.growth;
				const uint64_t from = growth.from[b];
				// What it wrote, right after what the piece holds, copied with it; not written yet, it writes there. Nothing is
				// copied as it is made.
				if (growth.written && growth.to[b] > from) {
					runs.push_back({ growth.at[b] + from, at + from, growth.to[b] - from });
				}
				growth.at[b] = static_cast<uint32_t>(at);
				growth.moves[b] = false;
			}
			piece.at[b] = static_cast<uint32_t>(at);
			piece.movedOn = mFrame;
		}
	}

	void MeshPool::finish() {
		if (!mRemake) {
			return;
		}
		waitFor(*mRemake);
		const auto remake = std::move(mRemake);
		put(*remake);
	}

	void MeshPool::waitFor(Remake& remake) {
		int waiting = Remake::kWaiting;
		if (remake.state.compare_exchange_strong(waiting, Remake::kRunning)) {
			run(remake);
			remake.state = Remake::kDone;
			return;
		}
		while (remake.state.load() != Remake::kDone) {
			std::this_thread::yield();
		}
	}

	MeshPool::Room MeshPool::grow(const uint32_t id, const Units to) {
		if (laying()) {
			return Room::Wait;
		}
		auto& piece = mPieces[id];
		const bool holding = !piece.held.none();
		// Each buffer: the piece's end where that is free (or nothing is added), else a range it is moved to.
		struct Taken {
			bool ok = false;
			uint64_t first = 0;
			uint64_t count = 0;
			uint32_t at = 0;
			bool moves = false;
		};
		std::array<Taken, 2> taken;
		for (size_t b = 0; b < 2; ++b) {
			auto& free = mFree[b];
			const uint64_t from = piece.held[b];
			const uint64_t start = piece.at[b];
			if (holding && free.takeAt(start + from, to[b] - from)) {
				taken[b] = { true, start + from, to[b] - from, static_cast<uint32_t>(start), false };
			}
			else if (const uint64_t at = free.take(to[b]); at != kNone) {
				taken[b] = { true, at, to[b], static_cast<uint32_t>(at), holding && from > 0 };
			}
		}
		if (taken[0].ok && taken[1].ok) {
			auto growth = std::make_shared<Growth>();
			growth->piece = id;
			growth->from = piece.held;
			growth->to = to;
			for (size_t b = 0; b < 2; ++b) {
				growth->at[b] = taken[b].at;
				growth->moves[b] = taken[b].moves;
			}
			piece.growth = std::move(growth);
			++mGrowing;
			mWaitSince = {};
			return Room::Taken;
		}
		for (size_t b = 0; b < 2; ++b) {
			if (taken[b].ok) {
				mFree[b].give(taken[b].first, taken[b].count);
			}
		}
		// Short of room in one or both: wait for what was let go of or moved out of the way, clear a stretch, or make the
		// buffer larger or lay it again -- each buffer weighed, so the frame's end knows what both are short of.
		std::array<uint64_t, 2> remake{};
		bool waits = false;
		for (size_t b = 0; b < 2; ++b) {
			if (taken[b].ok) {
				continue;
			}
			const auto& free = mFree[b];
			const uint64_t need = to[b];
			if (mClearedBy[b] != 0) {
				mShortWhileCleared[b] += need;
				waits = true;
				continue;
			}
			const uint64_t retired = mRetiredUnits[b];
			// What was let go of is given back once the frames in flight then are done: waited for while it and the free room
			// would hold the ask, as long as that takes at most -- it may come back in pieces too short still.
			if (retired > 0 && free.free() + retired >= need) {
				if (mWaitSince[b] == 0) {
					mWaitSince[b] = mFrame;
				}
				if (mFrame - mWaitSince[b] <= static_cast<uint64_t>(mFramesInFlight) + 1) {
					waits = true;
					continue;
				}
			}
			mWaitSince[b] = 0;
			// Room enough free in all but in ranges too short: one stretch cleared for every growth of the frame short of room
			// (end), which they wait for together.
			if (free.free() >= need) {
				mShort[b] += need;
				waits = true;
				continue;
			}
			// Not enough in all, at the budget's bound (no step worth a copy left to grow by): what was let go of and the
			// growths on their way, each letting go of its old place once made, waited for as long as they last -- the plan,
			// an eighth inside the budget, fits once they are done.
			if (mRoom[b] + mRoom[b] / 8 > roomMost(b) && (retired > 0 || mGrowing > 0)) {
				waits = true;
				continue;
			}
			remake[b] = need;
		}
		if (waits) {
			return Room::Wait;
		}
		// Made larger, or laid again at the bound, by a worker: waited for, as every growth waits while one is on its way.
		if (mRemake) {
			return Room::Wait;
		}
		return remakeFor(remake) ? Room::Wait : Room::NoRoom;
	}

	void MeshPool::made(const uint32_t id) {
		auto& piece = mPieces[id];
		const auto growth = std::move(piece.growth);
		// What it held moved where the growth wrote the rest after it, and let go of where it lay.
		Place from;
		Units left;
		for (size_t b = 0; b < 2; ++b) {
			if (growth->moves[b]) {
				copyWithin(b, piece.at[b], growth->at[b], piece.held[b]);
				from[b] = piece.at[b];
				left[b] = piece.held[b];
			}
		}
		retire(from, left);
		piece.at = growth->at;
		piece.held = growth->to;
		piece.movedOn = mFrame;
		--mGrowing;
	}

	void MeshPool::cut(const uint32_t id, const Units to) {
		auto& piece = mPieces[id];
		// Its end: the finer levels' vertices, and their indices after the coarser ones'.
		retire({ piece.at.vertex + to.vertices, piece.at.index + to.indices }, { piece.held.vertices - to.vertices, piece.held.indices - to.indices });
		piece.held = to;
	}

	void MeshPool::retire(const Place at, const Units units) {
		if (!units.none()) {
			mRetired.push_back({ mFrame, at, units });
			mRetiredUnits[0] += units.vertices;
			mRetiredUnits[1] += units.indices;
		}
	}

	void MeshPool::plan(const std::array<uint64_t, 2> streamed, const uint64_t budget) {
		mBudget = budget;
		for (size_t b = 0; b < 2; ++b) {
			mPlanned[b] = mWhole[b] + streamed[b];
		}
		mShrinkCheck = true;
	}

	void MeshPool::begin(const uint32_t framesInFlight) {
		++mFrame;
		mFramesInFlight = framesInFlight;
		if (mRemake && mRemake->state.load() == Remake::kDone) {
			const auto remake = std::move(mRemake);
			put(*remake);
		}
		// A stretch let go of on a frame is read by the frames recorded before it, done once framesInFlight more have begun;
		// one more for what goes up with the frame after it.
		std::erase_if(mRetired, [&](const Retired& retired) {
			if (mFrame - retired.frame <= static_cast<uint64_t>(framesInFlight) + 1) {
				return false;
			}
			for (size_t b = 0; b < 2; ++b) {
				mFree[b].give(retired.at[b], retired.units[b]);
				mRetiredUnits[b] -= retired.units[b];
			}
			// An end of a buffer it frees may let it be laid again smaller.
			mShrinkCheck = true;
			return true;
		});
		for (auto& by : mClearedBy) {
			by = by != 0 && mFrame >= by ? 0 : by;
		}
		// The buffers made as large as the plan holds, and an eighth more, as soon as it holds more: what it adds finds its
		// room free at their end, none waiting for a stretch cleared for it. By the plan alone: what is let go of and still
		// read comes and goes with the frames, and the room it takes for them is made as it is short. A step too short to be
		// worth a copy of all it holds is not made: what it adds waits for room within the buffer as it is.
		if (made() && !mRemake) {
			std::array<uint64_t, 2> room = mRoom;
			bool grows = false;
			for (size_t b = 0; b < 2; ++b) {
				if (mPlanned[b] + mPlanned[b] / 8 <= mRoom[b]) {
					continue;
				}
				const uint64_t grown = grownTo(b, 0, false);
				if (grown != 0 && grown >= mRoom[b] + mRoom[b] / 8) {
					room[b] = grown;
					grows = true;
				}
			}
			if (grows) {
				larger(room, false);
			}
		}
	}

	void MeshPool::end() {
		// One stretch cleared for all the growths short of room, or the buffer made larger, or laid again, where none can be
		// -- or where they ask more while a stretch is on its way than it was cleared for.
		if (made() && !laying()) {
			std::array<uint64_t, 2> left{};
			for (size_t b = 0; b < 2; ++b) {
				if (mShort[b] > 0 && mClearedBy[b] == 0 && !clear(b, mShort[b])) {
					left[b] = mShort[b];
				}
			}
			// Laid with as much of it free at its end as is free in all; the other with it where its growths are short too.
			const bool broken = (mClearedBy[0] != 0 && mShortWhileCleared[0] > mClearedFor[0])
				|| (mClearedBy[1] != 0 && mShortWhileCleared[1] > mClearedFor[1]);
			for (size_t b = 0; broken && b < 2; ++b) {
				const uint64_t asked = mShortWhileCleared[b] + mShort[b];
				if (asked > 0) {
					left[b] = (std::max)(left[b], (std::min)(asked, mFree[b].free()));
				}
			}
			if ((left[0] > 0 || left[1] > 0) && !mRemake) {
				remakeFor(left);
			}
		}
		mShort = {};
		mShortWhileCleared = {};
		// After the levels let go of this frame: no piece moved out of the way that was about to be made smaller.
		shrink();
	}

	void MeshPool::shrink() {
		if (!made() || !mShrinkCheck || mRemake) {
			return;
		}
		mShrinkCheck = false;
		// A buffer laid again smaller once it is half as large again as what it is to hold, and a few MiB more than that: a
		// little over it, it would be made smaller and larger back and forth. What it holds comes before its end whatever lay
		// there.
		std::array<uint64_t, 2> want{};
		for (size_t b = 0; b < 2; ++b) {
			want[b] = (std::max)(roomWanted(b, 0), kInitial[b]);
		}
		// Past the budget together, made larger past it for what was held and asked at once: both laid again as roomWanted
		// asks once that is inside it.
		const bool over = mBudget != UINT64_MAX && mRoom[0] * kVertexBytes + mRoom[1] * kIndexBytes > mBudget
			&& want[0] * kVertexBytes + want[1] * kIndexBytes <= mBudget;
		std::array<bool, 2> smaller{};
		for (size_t b = 0; b < 2; ++b) {
			smaller[b] = mRoom[b] > want[b] + want[b] / 2 + kShrinkPast[b] || (over && mRoom[b] > want[b]);
		}
		if (smaller[0] || smaller[1]) {
			lay(smaller, { smaller[0] ? want[0] : mRoom[0], smaller[1] ? want[1] : mRoom[1] }, {});
		}
	}

	bool MeshPool::clear(const size_t b, const uint64_t count) {
		auto& free = mFree[b];
		// The pieces that may be moved now: none growing, none come where it is this frame.
		std::vector<MeshStreaming::Piece> pieces;
		std::vector<uint32_t> ids;
		for (uint32_t id = 0; id < mPieces.size(); ++id) {
			const auto& piece = mPieces[id];
			if (piece.growth || piece.movedOn == mFrame || piece.held[b] == 0) {
				continue;
			}
			pieces.push_back({ piece.at[b], piece.held[b] });
			ids.push_back(id);
		}
		const auto cleared = MeshStreaming::clearing(free, pieces, count);
		if (cleared.first == kNone || cleared.count == 0) {
			return false;
		}
		// The stretch's free ranges taken, its pieces moved out -- each a copy on the device, read from the next frame on --,
		// and the stretch let go of whole, so it is given back as one once no frame in flight reads it.
		const uint64_t end = cleared.first + cleared.count;
		std::vector<std::pair<uint64_t, uint64_t>> within;
		auto it = free.ranges().upper_bound(cleared.first);
		if (it != free.ranges().begin()) {
			--it;
		}
		for (; it != free.ranges().end() && it->first < end; ++it) {
			const uint64_t from = (std::max)(it->first, cleared.first);
			const uint64_t to = (std::min)(it->first + it->second, end);
			if (to > from) {
				within.emplace_back(from, to - from);
			}
		}
		for (const auto& [at, length] : within) {
			free.takeAt(at, length);
		}
		for (size_t k = 0; k < cleared.moved.size(); ++k) {
			const uint32_t id = ids[cleared.moved[k]];
			const auto& from = pieces[cleared.moved[k]];
			auto& piece = mPieces[id];
			free.takeAt(cleared.to[k], from.count);
			copyWithin(b, from.first, cleared.to[k], from.count);
			piece.at[b] = static_cast<uint32_t>(cleared.to[k]);
			piece.movedOn = mFrame;
			mMoved.push_back(id);
		}
		Place at;
		Units units;
		at[b] = static_cast<uint32_t>(cleared.first);
		units[b] = static_cast<uint32_t>(cleared.count);
		retire(at, units);
		mClearedBy[b] = mFrame + mFramesInFlight + 2;
		mClearedFor[b] = cleared.count;
		++mClearings;
		return true;
	}

	std::vector<uint32_t> MeshPool::takeMoved() {
		std::vector<uint32_t> out;
		out.swap(mMoved);
		return out;
	}

	void MeshPool::copyWithin(const size_t b, const uint64_t from, const uint64_t to, const uint64_t count) {
		if (count == 0 || from == to) {
			return;
		}
		// The pieces moved in a frame each go from where it lay into what was free: none reads what another writes, so they
		// are one move, after whatever was asked before them.
		const bool same = mMoves.size() > (mSealed ? mSealedMoves : 0) && mMoves.back().fromIndices == mIndices && mMoves.back().toIndices == mIndices
			&& mMoves.back().fromStreams == mStreams && mMoves.back().toStreams == mStreams;
		if (!same) {
			Move move;
			move.fromStreams = mStreams;
			move.toStreams = mStreams;
			move.fromIndices = mIndices;
			move.toIndices = mIndices;
			mMoves.push_back(std::move(move));
		}
		(b == 0 ? mMoves.back().vertices : mMoves.back().indices).push_back({ from, to, count });
		mMovedBytes += count * kUnitBytes[b];
	}

	void MeshPool::seal() {
		mSealed = true;
		mSealedMoves = mMoves.size();
		mSealedFrom = mMovedFrom.size();
		mBoundStreams = mStreams;
		mBoundIndices = mIndices;
	}

	void MeshPool::takeMoves(std::vector<Move>& moves, std::vector<Render::BufferHandle>& left) {
		// The moves asked before the frame was sealed, and the buffers they leave; those after are the next frame's.
		moves.assign(std::make_move_iterator(mMoves.begin()), std::make_move_iterator(mMoves.begin() + static_cast<std::ptrdiff_t>(mSealedMoves)));
		mMoves.erase(mMoves.begin(), mMoves.begin() + static_cast<std::ptrdiff_t>(mSealedMoves));
		left.assign(mMovedFrom.begin(), mMovedFrom.begin() + static_cast<std::ptrdiff_t>(mSealedFrom));
		mMovedFrom.erase(mMovedFrom.begin(), mMovedFrom.begin() + static_cast<std::ptrdiff_t>(mSealedFrom));
		mSealed = false;
		mSealedMoves = 0;
		mSealedFrom = 0;
	}

	void MeshPool::recordMoves(const Render::CommandListHandle cmd, const std::vector<Move>& moves, std::vector<Render::BufferHandle> left) {
		SFE_PROFILE_ZONE("Mesh pool moves recorded");
		auto* rhi = Engine::instance()->rhi();
		for (const auto buffer : mCopiedFrom) {
			if (buffer) {
				rhi->destroyBuffer(buffer);
			}
		}
		mCopiedFrom = std::move(left);
		if (moves.empty()) {
			return;
		}
		using Render::AccessMask;
		using Render::PipelineStage;
		std::vector<Render::RenderHardwareInterface::BufferCopy> regions;
		const auto copy = [&](const Render::BufferHandle from, const Render::BufferHandle to, const std::vector<Run>& runs, const size_t stride) {
			regions.clear();
			for (const auto& run : runs) {
				regions.push_back({ run.from * stride, run.to * stride, run.count * stride });
			}
			if (!regions.empty()) {
				rhi->cmdCopyBufferRegions(cmd, from, to, regions.data(), regions.size());
			}
		};
		// In the order they were asked: a buffer made larger after a piece was moved in it copies what the move wrote, a
		// piece moved after reads what the larger one was filled with.
		for (const auto& move : moves) {
			// After what the writes and the moves before wrote.
			rhi->cmdPipelineBarrier(cmd, { PipelineStage::Transfer, PipelineStage::Transfer, AccessMask::TransferWrite, AccessMask::TransferRead });
			for (uint32_t stream = 0; stream < VertexStreams::kCount; ++stream) {
				copy(move.fromStreams[stream], move.toStreams[stream], move.vertices, kStrides[stream]);
			}
			copy(move.fromIndices, move.toIndices, move.indices, kIndexBytes);
		}
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Transfer,
			PipelineStage::VertexInput | PipelineStage::VertexShader | PipelineStage::FragmentShader | PipelineStage::Compute,
			AccessMask::TransferWrite, AccessMask::VertexAttributeRead | AccessMask::IndexRead | AccessMask::ShaderRead });
	}

	void MeshPool::write(const Place at, const Vertex3D* vertices, const size_t vertexCount, const uint32_t* indices, const size_t indexCount) {
		std::lock_guard lock(mWriteMutex);
		writeVertices(at.vertex, vertices, vertexCount);
		writeIndices(at.index, indices, indexCount);
		mSentBytes += vertexCount * kVertexBytes + indexCount * kIndexBytes;
	}

	void MeshPool::writeGrowth(Growth& growth, const Vertex3D* vertices, const size_t vertexCount, const uint32_t* indices, const size_t indexCount) {
		// Where it lies as it is written: laid again meanwhile, it was told where.
		std::lock_guard lock(mWriteMutex);
		writeVertices(size_t{ growth.at.vertex } + growth.from.vertices, vertices, vertexCount);
		writeIndices(size_t{ growth.at.index } + growth.from.indices, indices, indexCount);
		growth.written = true;
		mSentBytes += vertexCount * kVertexBytes + indexCount * kIndexBytes;
	}

	void MeshPool::writeVertices(const size_t first, const Vertex3D* vertices, const size_t count) {
		if (count == 0 || !mStreams[0]) {
			return;
		}
		std::vector<VertexStreams::Place> places(count);
		std::vector<VertexStreams::Surface> surfaces(count);
		std::vector<VertexStreams::Skin> skins(count);
		VertexStreams::pack(vertices, count, places.data(), surfaces.data(), skins.data());
		auto* rhi = Engine::instance()->rhi();
		rhi->updateBuffer(mStreams[VertexStreams::kPlace], first * sizeof(VertexStreams::Place), count * sizeof(VertexStreams::Place), places.data());
		rhi->updateBuffer(mStreams[VertexStreams::kSurface], first * sizeof(VertexStreams::Surface), count * sizeof(VertexStreams::Surface), surfaces.data());
		rhi->updateBuffer(mStreams[VertexStreams::kSkin], first * sizeof(VertexStreams::Skin), count * sizeof(VertexStreams::Skin), skins.data());
	}

	void MeshPool::writeIndices(const size_t first, const uint32_t* indices, const size_t count) {
		if (count == 0 || !mIndices) {
			return;
		}
		Engine::instance()->rhi()->updateBuffer(mIndices, first * sizeof(uint32_t), count * sizeof(uint32_t), indices);
	}

	MeshPool::Status MeshPool::status() const {
		Status status;
		status.capacityBytes = mRoom[0] * kVertexBytes + mRoom[1] * kIndexBytes;
		status.plannedBytes = mPlanned[0] * kVertexBytes + mPlanned[1] * kIndexBytes;
		status.wholeBytes = mWhole[0] * kVertexBytes + mWhole[1] * kIndexBytes;
		for (const auto& retired : mRetired) {
			status.retiredBytes += retired.units.vertices * kVertexBytes + uint64_t{ retired.units.indices } * kIndexBytes;
		}
		status.freeBytes = mFree[0].free() * kVertexBytes + mFree[1].free() * kIndexBytes;
		status.largestFreeBytes = mFree[0].largest() * kVertexBytes + mFree[1].largest() * kIndexBytes;
		status.freePieces = mFree[0].pieces() + mFree[1].pieces();
		status.remaking = static_cast<bool>(mRemake);
		status.sentBytes = mSentBytes.load();
		status.movedBytes = mMovedBytes;
		status.resized = mResized;
		status.clearings = mClearings;
		return status;
	}
}

#pragma once
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

#include "MeshStreamingPlan.h"
#include "VertexStreams.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE {
	// Where the meshes lie on the device (MeshVaoRegistry's): every mesh shares one set of vertex buffers and one index
	// buffer, so a draw differs from the next only in its ranges -- which is what lets one indirect call cover many meshes.
	// The vertices are kept in streams (VertexStreams), a buffer each, at the same place in every one.
	//
	// Each buffer is given out as ranges of its units, vertices and indices (MeshStreaming::FreeRanges): what is put up for
	// good, nearest the start where it fits, never moved; and pieces, units of both held from a place, grown and cut at
	// their end (a streamed chain's levels, the finer last), moved where room is wanted. Where no free range is as long as a
	// piece asks, though the free ones together are, the pieces of the stretch that holds the least are moved out of it
	// (MeshStreaming::clearing), and once no frame in flight reads it the stretch is free whole.
	//
	// Where the free ones together are not, the buffer is made larger, everything where it is: as long as what the plan
	// holds and an eighth more (plan), or as what it holds with the ask, a quarter larger at least -- within what the
	// plan's budget leaves of the other unless what it holds and is asked for is not. At that bound, an ask past it lays it
	// again instead: every piece laid anew around what stays, the largest first, its free room gathered at its end
	// (MeshStreaming::layAgain). It is laid again smaller once it is half as large again as what it is to hold, or both are
	// past the budget where that fits inside it.
	//
	// Made larger for what is put up, the new buffers are made at once, past the bound if they must be (a laying again
	// takes them back inside it); made larger for the streaming, and laid again always, they are made -- and the laying
	// worked out, with what changes with it (Owner) -- by a worker, and put in place by the device's thread at the start of
	// a later frame (begin) in a fraction of a millisecond. While a laying is worked out nothing changes where the pieces lie
	// (laying): no growth is begun nor made, none is cut or moved, and what is put up waits for it (finish). Either way the
	// new buffers are filled from the old ones on the device at the start of the next frame's list (recordMoves), and till
	// then the frames draw from the old ones -- the rest of a frame they were put in place in, and the frames recorded
	// before, for which the RHI keeps them.
	//
	// The caller holds a lock of its own round every call but those named any thread (MeshVaoRegistry's mutex).
	class MeshPool {
	public:
		static constexpr uint64_t kVertexBytes = sizeof(VertexStreams::Place) + sizeof(VertexStreams::Surface);
		static constexpr uint64_t kIndexBytes = sizeof(uint32_t);
		using Run = MeshStreaming::Run;

		// A place in both buffers, and units of each; [0] the vertices', [1] the indices'.
		struct Place {
			uint32_t vertex = 0;
			uint32_t index = 0;
			uint32_t& operator[](const size_t b) { return b == 0 ? vertex : index; }
			uint32_t operator[](const size_t b) const { return b == 0 ? vertex : index; }
		};
		struct Units {
			uint32_t vertices = 0;
			uint32_t indices = 0;
			uint32_t& operator[](const size_t b) { return b == 0 ? vertices : indices; }
			uint32_t operator[](const size_t b) const { return b == 0 ? vertices : indices; }
			bool none() const { return vertices == 0 && indices == 0; }
		};

		// A piece made to hold more, on its way (grow): what it holds as it began and once made, where it lies then, and by
		// buffer whether what it holds goes there by a copy (else it grows at its end, or holds none). What it adds written
		// by a worker (writeGrowth) after what it holds; made by the device's thread (made). Laid again meanwhile, it is
		// told where it lies then, what it holds copied there.
		struct Growth {
			uint32_t piece = 0;
			Units from;
			Units to;
			Place at;
			std::array<bool, 2> moves{};
			bool written = false; // under the write lock
		};
		struct Piece {
			Place at;
			Units held;
			uint64_t movedOn = 0; // the frame it last came where it is: grown, moved, or laid again
			std::shared_ptr<Growth> growth; // on its way
		};

		// The buffers made anew by a worker: larger, or laid again (`lay`), where each piece lies in them worked out too.
		struct Remake {
			bool lay = false;
			std::array<bool, 2> anew{};      // by buffer
			std::array<uint64_t, 2> was{};   // its length as it was asked
			std::array<uint64_t, 2> room{};  // and as it is made: made larger, as asked; laid again, at least that
			std::array<uint64_t, 2> ask{};   // laid again: the free range wanted at its end
			// Laid again: the ranges free or let go of as it was asked, what stays where it is, the pieces laid (their ids, in
			// the order of laid.at) and where, the room left free.
			std::array<std::vector<std::pair<uint64_t, uint64_t>>, 2> known;
			std::array<std::vector<MeshStreaming::Piece>, 2> fixed;
			std::array<std::vector<uint32_t>, 2> laidPieces;
			std::array<MeshStreaming::Laid, 2> laid;
			// Every piece's place once it is put in place, by its id.
			std::vector<Place> places;
			std::array<Render::BufferHandle, VertexStreams::kCount> streams{};
			Render::BufferHandle indices;
			// Taken by whoever runs it first: a worker, or a thread that waits for it (finish, waitFor).
			enum State : int { kWaiting, kRunning, kDone };
			std::atomic<int> state{ kWaiting };
		};
		// What changes with the pool laid again (the registry's table). prepare: by the worker that lays it, from where each
		// piece lies in it (Remake::places) and what does not change while it is worked out, read with no lock. put: with
		// it, on the device's thread under the caller's lock.
		struct Owner {
			virtual ~Owner() = default;
			virtual void prepare(const Remake& remake) = 0;
			virtual void put(const Remake& remake) = 0;
		};
		// `skins`: what the vertices written that hang from bones are looked up in (VertexStreams::pack), theirs added before.
		MeshPool(Owner* owner, const VertexStreams::SkinList& skins) : mOwner(owner), mSkins(skins) {}

		// Put up, on the device's thread, a remake on its way put in place first: ranges of `units` for what is held for
		// good, nearest the buffers' start, never moved (`spare`: a quarter more room made where they are made larger); or
		// for many pieces' first units, one range of each, each piece given its part (addPiece). The buffers made larger at
		// once where none is free that long. False past 2^32 of either, nothing taken.
		bool takeWhole(Units units, Place& at, bool spare);
		bool takeRoots(Units units, Place& at);
		// What was taken and is written once all is (takeWhole's, while takeRoots may make the buffers larger): no buffer made
		// larger copies the old one's bytes there, which would land on what is written. Units none once it is written.
		void unwritten(Place at, Units units);
		// A piece holding `held` from `at` (within takeRoots' range): its id, the next.
		uint32_t addPiece(Place at, Units held);
		// Room for `units` more than are free in one range, made at once: many models about to be put up one after another
		// (ModelLoader::loadAll) make the buffers larger once, not each time they are full.
		void reserve(Units units);

		// Written from `at`. Any thread.
		void write(Place at, const Vertex3D* vertices, size_t vertexCount, const uint32_t* indices, size_t indexCount);
		// What a growth adds, written where it lies after what the piece holds as it began. Any thread (a worker).
		void writeGrowth(Growth& growth, const Vertex3D* vertices, size_t vertexCount, const uint32_t* indices, size_t indexCount);

		const Piece& piece(const uint32_t id) const { return mPieces[id]; }
		// Buffer `b`'s free ranges, in its units.
		const MeshStreaming::FreeRanges& free(const size_t b) const { return mFree[b]; }
		// How a growth finds its room.
		enum class Room { Taken, Wait, NoRoom };
		// Piece `id` made to hold `to` (more of either, none less): its end where that is free, else a range it is moved to
		// -- Taken, the growth its own (piece(id).growth). Wait while what was let go of or moved out of the way makes room in
		// a few frames, while the free ranges together would hold it (one stretch cleared at the frame's end for all such),
		// while the buffers are made anew or laid again, or once that is begun for it. NoRoom past 2^32.
		Room grow(uint32_t id, Units to);
		// Its growth made, written: it holds `to` where the growth put it, what it held moved there by a copy and let go of
		// where it lay.
		void made(uint32_t id);
		// Made to hold `to` (less of each): its end let go of, all of it with none.
		void cut(uint32_t id, Units to);

		// The units the streamed pieces hold once a plan is made, by buffer, and the bytes it gave the two buffers together:
		// what the buffers are made as large as, with what is held for good, and an eighth more.
		void plan(std::array<uint64_t, 2> streamed, uint64_t budget);
		// Once a frame on the device's thread, first: what no frame in flight reads any more given back, a remake a worker
		// is done with put in place, and the buffers made larger as the plan holds.
		void begin(uint32_t framesInFlight);
		// Whether a laying again is on its way: nothing of where the pieces lie may change till it is put in place.
		bool laying() const { return mRemake && mRemake->lay; }
		// Whether nothing is still to be copied on the device to where it lies now, nor will be moved from there unasked: what is
		// written where a piece lies (write) stays.
		bool settled() const { return mMoves.empty() && !laying(); }
		// After the frame's growths and cuts: one stretch cleared for each buffer whose growths were short of room in one
		// range (or the buffer made larger, or laid again), and the buffers laid again smaller where they hold far less than
		// they can.
		void end();
		// The pieces moved since the last call: their owner tells where they lie.
		std::vector<uint32_t> takeMoved();
		// A remake on its way done here, or waited for, and put in place. The device's thread.
		void finish();
		// The remake on its way, if any; done here, or waited for, not put in place (the next begin does): any thread, the
		// caller's lock not held.
		std::shared_ptr<Remake> remaking() const { return mRemake; }
		void waitFor(Remake& remake);
		uint64_t frame() const { return mFrame; }

		// The frame's buffers taken: the moves asked till now its, the buffers drawn from in it those made then.
		void seal();
		bool sealed() const { return mSealed; }
		// Its buffers let go of (Render::DeviceLife), what lies where in them kept: makeOnDevice makes them again as long,
		// empty, for the owner to write what they held. Nothing on its way (finish), the device idle.
		void letGoOfDevice();
		void makeOnDevice();
		const std::array<Render::BufferHandle, VertexStreams::kCount>& boundStreams() const { return mBoundStreams; }
		Render::BufferHandle boundIndices() const { return mBoundIndices; }
		// The sealed frame's moves, with the buffers they leave; record them outside the caller's lock.
		struct Move {
			std::array<Render::BufferHandle, VertexStreams::kCount> fromStreams{};
			std::array<Render::BufferHandle, VertexStreams::kCount> toStreams{};
			Render::BufferHandle fromIndices;
			Render::BufferHandle toIndices;
			std::vector<Run> vertices;
			std::vector<Run> indices;
		};
		void takeMoves(std::vector<Move>& moves, std::vector<Render::BufferHandle>& left);
		// Them recorded into `cmd` in the order they were asked, each buffer's runs one command; the buffers the frame before
		// copied from let go of. The device's thread.
		void recordMoves(Render::CommandListHandle cmd, const std::vector<Move>& moves, std::vector<Render::BufferHandle> left);

		struct Status {
			uint64_t capacityBytes = 0;
			uint64_t plannedBytes = 0;
			uint64_t wholeBytes = 0;
			uint64_t retiredBytes = 0;
			uint64_t freeBytes = 0;
			uint64_t largestFreeBytes = 0;
			size_t freePieces = 0;
			bool remaking = false;
			uint64_t sentBytes = 0;
			uint64_t movedBytes = 0;
			uint64_t resized = 0;
			uint64_t clearings = 0;
		};
		Status status() const;

	private:
		// A stretch let go of on a frame, given back once the frames in flight then are done.
		struct Retired {
			uint64_t frame = 0;
			Place at;
			Units units;
		};

		// `count` units of buffer `b`, the best fit (nearest the start with `first`): the buffers made larger at once where
		// none is free that long. False past 2^32.
		bool take(size_t b, uint64_t count, bool first, bool spare, uint64_t& at);
		// Buffer `b` made larger at once for `count` units more at its end (a quarter more with `spare`), past the budget's
		// bound if it must; the other made with it where neither is yet. False past 2^32.
		bool largerNow(size_t b, uint64_t count, bool spare);
		// The length buffer `b` is made larger to for `count` units more and what roomWanted asks, a quarter larger at least,
		// within roomMost unless what it holds and is asked for is not. 0 past 2^32.
		uint64_t grownTo(size_t b, uint64_t count, bool spare) const;
		// The buffers made `room` long where that is longer, everything where it is: at once, or by a worker.
		void larger(std::array<uint64_t, 2> room, bool now);
		// Those `anew` laid again by a worker, `room` long at least with a free range of `ask` at their end.
		void lay(std::array<bool, 2> anew, std::array<uint64_t, 2> room, std::array<uint64_t, 2> ask);
		// By buffer, `count` units short where the free ranges together do not hold them: made larger, or laid again at the
		// budget's bound, by a worker. False past 2^32.
		bool remakeFor(std::array<uint64_t, 2> count);
		void start(const std::shared_ptr<Remake>& remake);
		// A remake worked out and its buffers made: by whoever takes it first.
		void run(Remake& remake);
		// Its buffers made, those `anew`, `room` long.
		static void makeBuffers(Remake& remake);
		void workOut(Remake& remake, size_t b) const;
		void put(Remake& remake);
		// The runs that fill buffer `b` made larger: all it holds where it is, what is free, let go of or written after this
		// left out -- the bytes written after land before the copy.
		void largerRuns(size_t b, std::vector<Run>& runs) const;
		// And laid again: what stays, and each piece from where it lay to where it is laid, a growth's part with it where it
		// is written; the growths told where they lie now.
		void layRuns(Remake& remake, size_t b, std::vector<Run>& runs);
		// The most units buffer `b` is made: what the budget leaves of the other as it is; no bound while no plan names one.
		uint64_t roomMost(size_t b) const;
		// What it holds once the plan is made, or holds now with `count` more, whichever is more, and an eighth more.
		uint64_t roomWanted(size_t b, uint64_t count) const;
		void shrink();
		// A stretch of `count` units of buffer `b` made free: its pieces moved out (each a copy on the device), the stretch
		// let go of whole. False where none can be.
		bool clear(size_t b, uint64_t count);
		void retire(Place at, Units units);
		// A copy on the device in buffer `b` as it is now, from `from` to `to`, `count` units.
		void copyWithin(size_t b, uint64_t from, uint64_t to, uint64_t count);
		// Under the write lock.
		void writeVertices(size_t first, const Vertex3D* vertices, size_t count);
		void writeIndices(size_t first, const uint32_t* indices, size_t count);
		bool made() const { return mStreams[0] && mIndices; }

		Owner* mOwner = nullptr;
		const VertexStreams::SkinList& mSkins;
		// What writes the buffers -- the device's thread putting meshes up, the workers writing growths -- one at a time, and
		// the buffers swapped and the growths told where they lie under it.
		mutable std::mutex mWriteMutex;
		// What is written: the buffers as last made; and what the frame draws from, as they were when it was sealed.
		std::array<Render::BufferHandle, VertexStreams::kCount> mStreams{};
		Render::BufferHandle mIndices;
		std::array<Render::BufferHandle, VertexStreams::kCount> mBoundStreams{};
		Render::BufferHandle mBoundIndices;
		// By buffer: its length, its free ranges, what is held for good, what is to be held once the plan is made, and what
		// was taken and is not written yet (unwritten).
		std::array<uint64_t, 2> mRoom{};
		std::array<MeshStreaming::FreeRanges, 2> mFree;
		std::array<uint64_t, 2> mWhole{};
		std::array<uint64_t, 2> mPlanned{};
		std::array<MeshStreaming::Piece, 2> mUnwritten{};
		// The bytes the last plan gave the two buffers together.
		uint64_t mBudget = UINT64_MAX;
		std::vector<Piece> mPieces;
		size_t mGrowing = 0;
		std::vector<Retired> mRetired;
		// What they hold together, by buffer: what a growth short of room weighs, thousands a frame, each against thousands.
		std::array<uint64_t, 2> mRetiredUnits{};
		// By buffer: the frame a growth first found no room on and waited for what was let go of, 0 while none waits; the
		// frame a stretch cleared is given back by, 0 while none is; and the room the frame's growths found none of in one
		// range though as much is free, one stretch cleared for all of them at the frame's end; the stretch's length, and
		// what the frame's growths asked while it is on its way -- past its length, more than it was cleared for: a buffer
		// broken up that far is laid again whole, not a stretch cleared every few frames for a few levels each.
		std::array<uint64_t, 2> mWaitSince{};
		std::array<uint64_t, 2> mClearedBy{};
		std::array<uint64_t, 2> mShort{};
		std::array<uint64_t, 2> mClearedFor{};
		std::array<uint64_t, 2> mShortWhileCleared{};
		bool mShrinkCheck = false;
		uint32_t mFramesInFlight = 2;
		uint64_t mFrame = 0;
		// The buffers being made anew, one remake at a time.
		std::shared_ptr<Remake> mRemake;
		std::vector<uint32_t> mMoved;
		// Since the frame was sealed: whether its moves are still to be recorded, and how many of mMoves and mMovedFrom are
		// its.
		bool mSealed = false;
		size_t mSealedMoves = 0;
		size_t mSealedFrom = 0;
		std::vector<Move> mMoves;
		std::vector<Render::BufferHandle> mMovedFrom;
		// The buffers the last frame's list copied from, let go of at the next (a backend may look them up as it sends the
		// list); the RHI keeps them until the frames that read them are done.
		std::vector<Render::BufferHandle> mCopiedFrom;
		uint64_t mResized = 0;
		uint64_t mClearings = 0;
		uint64_t mMovedBytes = 0;
		std::atomic<uint64_t> mSentBytes{ 0 };
	};
}

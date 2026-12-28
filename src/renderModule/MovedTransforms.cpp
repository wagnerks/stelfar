#include "renderModule/MovedTransforms.h"

#include <algorithm>
#include <numeric>
#include <utility>

namespace SFE::Render {
	namespace {
		// The runs of objects one after another among `movers`, as copies between their places and the objects' own.
		std::vector<RenderHardwareInterface::BufferCopy> copiesOf(const std::vector<uint32_t>& movers, const bool toObjects) {
			std::vector<RenderHardwareInterface::BufferCopy> copies;
			for (size_t first = 0; first < movers.size();) {
				size_t end = first + 1;
				while (end < movers.size() && movers[end] == movers[end - 1] + 1) {
					++end;
				}
				const size_t object = size_t{ movers[first] } * sizeof(Math::Mat4);
				const size_t place = first * sizeof(Math::Mat4);
				copies.push_back({ toObjects ? place : object, toObjects ? object : place, (end - first) * sizeof(Math::Mat4) });
				first = end;
			}
			return copies;
		}
	}

	MovedTransforms::Plan MovedTransforms::plan(std::vector<Staged> staged, const std::span<const uint32_t> before) {
		Plan out;
		// The objects that stood nowhere before, as spans in order.
		std::vector<std::pair<size_t, size_t>> fresh;
		for (const auto& run : staged) {
			if (run.previousToo && !run.matrices.empty()) {
				fresh.emplace_back(run.first, run.first + run.matrices.size());
			}
		}
		std::sort(fresh.begin(), fresh.end());
		size_t spans = 0;
		for (const auto& span : fresh) {
			if (spans > 0 && span.first <= fresh[spans - 1].second) {
				fresh[spans - 1].second = (std::max)(fresh[spans - 1].second, span.second);
			}
			else {
				fresh[spans++] = span;
			}
		}
		fresh.resize(spans);
		const auto isFresh = [&](const size_t object) {
			const auto after = std::upper_bound(fresh.begin(), fresh.end(), object, [](const size_t o, const auto& span) { return o < span.first; });
			return after != fresh.begin() && object < std::prev(after)->second;
		};

		std::vector<uint32_t> movers;
		std::vector<Math::Mat4> matrices;
		for (auto& run : staged) {
			if (run.previousToo) {
				if (!run.matrices.empty()) {
					out.straight.push_back(std::move(run));
				}
				continue;
			}
			bool open = false; // the last straight run is this one's, ending at the object before
			for (size_t i = 0; i < run.matrices.size(); ++i) {
				const size_t object = run.first + i;
				if (!isFresh(object)) {
					movers.push_back(static_cast<uint32_t>(object));
					matrices.push_back(run.matrices[i]);
					open = false;
					continue;
				}
				if (!open) {
					out.straight.push_back({ object, {}, true });
					open = true;
				}
				out.straight.back().matrices.push_back(run.matrices[i]);
			}
		}

		// In the objects' order, the last matrix of each.
		std::vector<uint32_t> order(movers.size());
		std::iota(order.begin(), order.end(), 0u);
		std::stable_sort(order.begin(), order.end(), [&](const uint32_t a, const uint32_t b) { return movers[a] < movers[b]; });
		for (const auto at : order) {
			if (!out.movers.empty() && out.movers.back() == movers[at]) {
				out.matrices.back() = matrices[at];
				continue;
			}
			out.movers.push_back(movers[at]);
			out.matrices.push_back(matrices[at]);
		}

		// The words that change: a mover's place, and none for one of the frame before's that moves no more.
		const auto word = [&](const uint32_t object, const uint32_t value) {
			if (out.slots.empty() || out.slots.back().first + out.slots.back().words.size() != object) {
				out.slots.push_back({ object, {} });
			}
			out.slots.back().words.push_back(value);
		};
		size_t now = 0;
		size_t was = 0;
		while (now < out.movers.size() || was < before.size()) {
			if (was == before.size() || (now < out.movers.size() && out.movers[now] < before[was])) {
				word(out.movers[now], static_cast<uint32_t>(now + 1));
				++now;
			}
			else if (now == out.movers.size() || before[was] < out.movers[now]) {
				word(before[was], 0u);
				++was;
			}
			else {
				if (now != was) {
					word(out.movers[now], static_cast<uint32_t>(now + 1));
				}
				++now;
				++was;
			}
		}
		return out;
	}

	void MovedTransforms::make(RenderHardwareInterface& rhi, const size_t objects) {
		letGo(rhi);
		BufferDesc desc;
		desc.size = objects * sizeof(uint32_t);
		desc.usage = BufferUsage::Storage;
		desc.cpuAccess = CpuAccess::None;
		desc.debugName = "Moved objects' places";
		desc.always = "a place for every entity";
		mSlots = rhi.createBuffer(desc); // zeros
		upload(rhi, {}, {});
	}

	void MovedTransforms::letGo(RenderHardwareInterface& rhi) {
		for (auto* buffer : { &mSlots, &mBefore, &mNow }) {
			if (*buffer) {
				rhi.destroyBuffer(*buffer);
			}
			*buffer = {};
		}
		mRoom = {};
		mMade = 0;
		mMovers.clear();
		mWaiting.clear();
	}

	void MovedTransforms::upload(RenderHardwareInterface& rhi, const BufferHandle transforms, std::vector<Staged> staged) {
		// The frame before's list never recorded: its movers' matrices are in no place yet.
		for (size_t i = 0; i < mWaiting.size(); ++i) {
			rhi.updateBuffer(transforms, size_t{ mMovers[i] } * sizeof(Math::Mat4), sizeof(Math::Mat4), &mWaiting[i]);
		}
		auto frame = plan(std::move(staged), mMovers);
		for (const auto& run : frame.straight) {
			rhi.updateBuffer(transforms, run.first * sizeof(Math::Mat4), run.matrices.size() * sizeof(Math::Mat4), run.matrices.data());
		}
		for (const auto& run : frame.slots) {
			rhi.updateBuffer(mSlots, run.first * sizeof(uint32_t), run.words.size() * sizeof(uint32_t), run.words.data());
		}
		mMovers = std::move(frame.movers);
		mWaiting = std::move(frame.matrices);
		if (const size_t room = mRoom.fit(mMovers.size(), 64); room != mMade) {
			mMade = room;
			for (auto* buffer : { &mBefore, &mNow }) {
				// The RHI keeps a destroyed buffer until the frames that may still bind it have finished.
				if (*buffer) {
					rhi.destroyBuffer(*buffer);
				}
				BufferDesc desc;
				desc.size = room * sizeof(Math::Mat4);
				desc.usage = BufferUsage::Storage;
				desc.cpuAccess = CpuAccess::None;
				desc.debugName = buffer == &mBefore ? "Moved objects before" : "Moved objects now";
				desc.always = "the frame before and this one of all that moves, its room by how many do";
				*buffer = rhi.createBuffer(desc);
			}
		}
		if (!mWaiting.empty()) {
			rhi.updateBuffer(mNow, 0, mWaiting.size() * sizeof(Math::Mat4), mWaiting.data());
		}
	}

	void MovedTransforms::record(RenderHardwareInterface& rhi, const CommandListHandle cmd, const BufferHandle transforms) {
		if (mWaiting.empty()) {
			return;
		}
		mWaiting.clear();
		// The frame before has read them all; each mover's matrix out of its object's place, then its new one in.
		rhi.cmdPipelineBarrier(cmd, { PipelineStage::AllCommands, PipelineStage::Transfer, AccessMask::ShaderRead | AccessMask::TransferWrite,
			AccessMask::TransferRead | AccessMask::TransferWrite });
		const auto out = copiesOf(mMovers, false);
		rhi.cmdCopyBufferRegions(cmd, transforms, mBefore, out.data(), out.size());
		rhi.cmdPipelineBarrier(cmd, { PipelineStage::Transfer, PipelineStage::Transfer, AccessMask::TransferRead | AccessMask::TransferWrite,
			AccessMask::TransferRead | AccessMask::TransferWrite });
		const auto in = copiesOf(mMovers, true);
		rhi.cmdCopyBufferRegions(cmd, mNow, transforms, in.data(), in.size());
		rhi.cmdPipelineBarrier(cmd, { PipelineStage::Transfer, PipelineStage::AllCommands, AccessMask::TransferWrite, AccessMask::ShaderRead });
	}
}

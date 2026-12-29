#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace SFE {
	// A table by number for the few things that are there among many numbers, or for so many of them that a copy of the table
	// as it grows is a cost of its own: its room is made a page of kPage numbers at a time where one is taken, and given back
	// with the last one of a page. A value stays where it is until it is erased. No lock of its own.
	template <class T, uint32_t kPage = 1024>
	class Paged {
		static_assert(kPage >= 64 && std::has_single_bit(kPage));

	public:
		T* find(const uint32_t at) { return const_cast<T*>(static_cast<const Paged&>(*this).find(at)); }
		const T* find(const uint32_t at) const {
			const size_t page = at / kPage;
			if (page >= mPages.size() || !mPages[page]) {
				return nullptr;
			}
			const uint32_t in = at % kPage;
			return (mPages[page]->held[in / 64] >> (in % 64)) & 1u ? &mPages[page]->values[in] : nullptr;
		}
		bool contains(const uint32_t at) const { return find(at) != nullptr; }

		// The value at a number, a T{} put there where none is.
		T& take(const uint32_t at) {
			const size_t index = at / kPage;
			if (index >= mPages.size()) {
				mPages.resize(index + 1);
			}
			auto& page = mPages[index];
			if (!page) {
				page = std::make_unique<Page>();
			}
			const uint32_t in = at % kPage;
			auto& word = page->held[in / 64];
			if (const uint64_t bit = uint64_t{ 1 } << (in % 64); !(word & bit)) {
				word |= bit;
				++page->count;
				++mSize;
			}
			return page->values[in];
		}

		bool erase(const uint32_t at) {
			auto* value = find(at);
			if (!value) {
				return false;
			}
			auto& page = mPages[at / kPage];
			--mSize;
			if (--page->count == 0) {
				page.reset();
				while (!mPages.empty() && !mPages.back()) {
					mPages.pop_back();
				}
				return true;
			}
			*value = T{};
			page->held[at % kPage / 64] &= ~(uint64_t{ 1 } << (at % 64));
			return true;
		}

		void clear() {
			mPages.clear();
			mPages.shrink_to_fit();
			mSize = 0;
		}

		size_t size() const { return mSize; }
		bool empty() const { return mSize == 0; }

		// `visit(number, value)` for each, the lowest number first; nothing is taken or erased meanwhile.
		template <class F>
		void each(F&& visit) { eachOf(*this, visit); }
		template <class F>
		void each(F&& visit) const { eachOf(*this, visit); }

		// The pages as they lie, for sending whole: kPage values from number `index` x kPage, T{} where none is; nullptr for a
		// page nothing is in.
		size_t pages() const { return mPages.size(); }
		const T* page(const size_t index) const { return index < mPages.size() && mPages[index] ? mPages[index]->values.data() : nullptr; }
		static constexpr uint32_t kPageSize = kPage;

	private:
		struct Page {
			std::array<T, kPage> values{};
			std::array<uint64_t, kPage / 64> held{};
			uint32_t count = 0;
		};

		template <class Self, class F>
		static void eachOf(Self& self, F& visit) {
			for (size_t index = 0; index < self.mPages.size(); ++index) {
				if (!self.mPages[index]) {
					continue;
				}
				auto& page = *self.mPages[index];
				for (uint32_t w = 0; w < page.held.size(); ++w) {
					for (uint64_t left = page.held[w]; left != 0; left &= left - 1) {
						const uint32_t in = w * 64 + static_cast<uint32_t>(std::countr_zero(left));
						visit(static_cast<uint32_t>(index) * kPage + in, page.values[in]);
					}
				}
			}
		}

		std::vector<std::unique_ptr<Page>> mPages;
		size_t mSize = 0;
	};
}

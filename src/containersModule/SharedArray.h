#pragma once

#include <cstddef>
#include <memory>
#include <vector>

namespace SFE {
	// A long list made once and only read since: its copies are the same list, not lists of their own.
	template<class T>
	class SharedArray {
	public:
		SharedArray() = default;
		SharedArray(std::vector<T> items) : mItems(std::make_shared<const std::vector<T>>(std::move(items))) {}

		size_t size() const { return mItems ? mItems->size() : 0; }
		bool empty() const { return size() == 0; }
		const T* data() const { return mItems ? mItems->data() : nullptr; }
		const T* begin() const { return data(); }
		const T* end() const { return data() + size(); }
		const T& operator[](const size_t i) const { return (*mItems)[i]; }

	private:
		std::shared_ptr<const std::vector<T>> mItems;
	};
}

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <utility>

namespace SFE {
	// One running program's hold of a file: while it lasts no other hold of the same file can be taken, by this program or
	// another on this machine, and it ends with the program however that ends. For files that belong to one run at a time --
	// a player's own, where two copies of a game are started side by side. The file holds nothing; it is made where there is
	// none, its folder too.
	class FileLock {
	public:
		// None while somebody holds it, or where it cannot be made.
		static std::optional<FileLock> take(const std::filesystem::path& file);

		~FileLock();
		FileLock(FileLock&& other) noexcept : mHandle(std::exchange(other.mHandle, kNone)) {}
		FileLock& operator=(FileLock&& other) noexcept {
			std::swap(mHandle, other.mHandle);
			return *this;
		}
		FileLock(const FileLock&) = delete;
		FileLock& operator=(const FileLock&) = delete;

	private:
		static constexpr intptr_t kNone = -1;
		explicit FileLock(intptr_t handle) : mHandle(handle) {}

		intptr_t mHandle = kNone; // the system's own: a HANDLE, or a file's descriptor
	};
}

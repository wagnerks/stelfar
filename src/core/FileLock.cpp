#include "FileLock.h"

#include <system_error>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace SFE {
	std::optional<FileLock> FileLock::take(const std::filesystem::path& file) {
		std::error_code error;
		if (file.has_parent_path()) {
			std::filesystem::create_directories(file.parent_path(), error);
		}
#if defined(_WIN32)
		// Shared with nobody, and gone from the folder as it is let go of.
		const HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
			FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
		if (handle == INVALID_HANDLE_VALUE) {
			return std::nullopt;
		}
		return FileLock(reinterpret_cast<intptr_t>(handle));
#else
		// The file stays: taken away, another run could lock the one gone while a third makes it anew.
		const int descriptor = ::open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
		if (descriptor < 0) {
			return std::nullopt;
		}
		if (::flock(descriptor, LOCK_EX | LOCK_NB) != 0) {
			::close(descriptor);
			return std::nullopt;
		}
		return FileLock(descriptor);
#endif
	}

	FileLock::~FileLock() {
		if (mHandle == kNone) {
			return;
		}
#if defined(_WIN32)
		CloseHandle(reinterpret_cast<HANDLE>(mHandle));
#else
		::close(static_cast<int>(mHandle));
#endif
	}
}

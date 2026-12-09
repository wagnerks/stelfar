#include "BinaryCache.h"

#include <cstdio>
#include <filesystem>
#include <thread>

#include "core/FileSystem.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace SFE::BinaryCache {
	std::string build() {
		std::filesystem::path exe;
#ifdef _WIN32
		wchar_t name[MAX_PATH]{};
		const DWORD length = GetModuleFileNameW(nullptr, name, MAX_PATH);
		exe = std::filesystem::path(std::wstring(name, length));
#else
		std::error_code linkError;
		exe = std::filesystem::read_symlink("/proc/self/exe", linkError);
#endif
		std::error_code ec;
		const auto size = std::filesystem::file_size(exe, ec);
		const auto written = std::filesystem::last_write_time(exe, ec).time_since_epoch().count();
		return exe.string() + "|" + std::to_string(size) + "|" + std::to_string(written);
	}

	void keepOnly(const std::string_view name, const uint64_t key) {
		const std::filesystem::path kept = path(name, key);
		const std::string prefix = std::string(name) + "_";
		std::error_code ec;
		for (const auto& entry : std::filesystem::directory_iterator(kept.parent_path(), ec)) {
			const auto file = entry.path().filename().string();
			if (entry.path() != kept && file.size() == prefix.size() + 16 + 4 && file.starts_with(prefix) && file.ends_with(".bin")) {
				std::error_code removeError;
				std::filesystem::remove(entry.path(), removeError);
			}
		}
	}

	uint64_t hash(const std::string_view text, uint64_t seed) {
		for (const char c : text) {
			seed = (seed ^ static_cast<uint8_t>(c)) * 1099511628211ull;
		}
		return seed;
	}

	std::string path(const std::string_view name, const uint64_t key) {
		char hex[17];
		std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(key));
		// Under the application's root, read and written alike: a cache is what the application's own runs made, so it is
		// neither looked for behind the root as an asset is nor written into the engine's folder where a file of that name
		// happens to be. Its folder is made here, for the first file of a cold cache.
		const auto file = (FileSystem::root() / "cache" / (std::string(name) + "_" + hex + ".bin")).lexically_normal();
		std::error_code ec;
		std::filesystem::create_directories(file.parent_path(), ec);
		return file.string();
	}

	// The temporary file is this thread's own: two threads building the same file at once would otherwise write into one.
	Writer::Writer(std::string path) : mPath(std::move(path)),
		mTemp(mPath + "." + std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())) + ".tmp"),
		mOut(mTemp, std::ios::binary | std::ios::trunc) {}

	Writer::~Writer() {
		if (!mCommitted) {
			mOut.close();
			std::error_code ec;
			std::filesystem::remove(mTemp, ec);
		}
	}

	bool Writer::commit() {
		mOut.close();
		if (!mOut) {
			return false;
		}
		std::error_code ec;
		std::filesystem::rename(mTemp, mPath, ec);
		mCommitted = !ec;
		return mCommitted;
	}

	Reader::Reader(const std::string& path) : mIn(path, std::ios::binary) {
		std::error_code ec;
		const auto size = std::filesystem::file_size(path, ec);
		mOk = mIn.is_open() && !ec;
		mRemaining = mOk ? size : 0;
	}

	void Reader::read(void* data, const size_t bytes) {
		if (!mOk || bytes > mRemaining) {
			mOk = false;
			return;
		}
		mIn.read(static_cast<char*>(data), static_cast<std::streamsize>(bytes));
		mOk = static_cast<bool>(mIn);
		mRemaining -= bytes;
	}

	uint64_t Reader::skipVector(const size_t elementSize) {
		uint64_t size = 0;
		value(size);
		if (!mOk || elementSize == 0 || size > mRemaining / elementSize) {
			mOk = false;
			return 0;
		}
		const uint64_t bytes = size * elementSize;
		mIn.seekg(static_cast<std::streamoff>(bytes), std::ios::cur);
		mOk = static_cast<bool>(mIn);
		mRemaining -= bytes;
		return size;
	}
}

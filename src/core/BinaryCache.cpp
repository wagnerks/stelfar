#include "BinaryCache.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <thread>
#include <utility>

#include "core/FileSystem.h"

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace SFE::BinaryCache {
	namespace {
		int processId() {
#ifdef _WIN32
			return _getpid();
#else
			return getpid();
#endif
		}
	}

	void keepNewest(const std::string_view name, const size_t many) {
		const std::string prefix = std::string(name) + "_";
		std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
		std::error_code ec;
		for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::path(path(name, 0)).parent_path(), ec)) {
			const auto file = entry.path().filename().string();
			if (file.size() == prefix.size() + 16 + 4 && file.starts_with(prefix) && file.ends_with(".bin")) {
				// One taken away meanwhile by another program has no time: the oldest, and gone already.
				std::error_code timeError;
				files.emplace_back(entry.last_write_time(timeError), entry.path());
			}
		}
		std::sort(files.begin(), files.end(), std::greater<>());
		for (size_t i = many; i < files.size(); ++i) {
			std::error_code removeError;
			std::filesystem::remove(files[i].second, removeError);
		}
	}

	void used(const std::string& path) {
		std::error_code ec;
		std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now(), ec);
	}

	uint64_t dropUnused(const float days) {
		using Clock = std::filesystem::file_time_type::clock;
		const auto folder = FileSystem::cacheRoot();
		const auto began = folder / "marked_since";
		std::error_code ec;
		if (!std::filesystem::exists(began, ec)) {
			std::filesystem::create_directories(folder, ec);
			std::ofstream{ began };
			return 0;
		}
		const auto last = Clock::now() - std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::ratio<86400>>(days));
		if (std::filesystem::last_write_time(began, ec) > last || ec) {
			return 0;
		}
		uint64_t bytes = 0;
		for (std::filesystem::directory_iterator entry(folder, ec), end; !ec && entry != end; entry.increment(ec)) {
			// A torn temporary one goes by its age as any other. One in use, or gone meanwhile, stays as it is.
			const auto kind = entry->path().extension();
			std::error_code error;
			if ((kind != ".bin" && kind != ".tmp") || entry->last_write_time(error) > last || error) {
				continue;
			}
			const auto size = entry->file_size(error);
			if (std::filesystem::remove(entry->path(), error)) {
				bytes += size;
			}
		}
		return bytes;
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
		// One folder, read and written alike: a cache is what the application's own runs made, so it is neither looked for
		// behind the root as an asset is nor written into the engine's folder where a file of that name happens to be. Its
		// folder is made here, for the first file of a cold cache.
		const auto file = (FileSystem::cacheRoot() / (std::string(name) + "_" + hex + ".bin")).lexically_normal();
		std::error_code ec;
		std::filesystem::create_directories(file.parent_path(), ec);
		return file.string();
	}

	// The temporary file is this thread's own, of this program: two building the same file at once would otherwise write
	// into one, and several programs may share a cache.
	Writer::Writer(std::string path) : mPath(std::move(path)),
		mTemp(mPath + "." + std::to_string(processId()) + "_" + std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())) + ".tmp"),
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
		// Marked as read, for dropUnused, not oftener than days are told apart by.
		if (mOk && std::filesystem::file_time_type::clock::now() - std::filesystem::last_write_time(path, ec) > std::chrono::hours(24) && !ec) {
			used(path);
		}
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

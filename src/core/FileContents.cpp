#include "FileContents.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <unordered_map>

#include "core/BinaryCache.h"
#include "core/ContentHash.h"
#include "core/FileSystem.h"

namespace SFE::FileContents {
	namespace {
		// A file as it was -- its place, size and time, hashed -- and what was in it. The table is only ever added to, by several
		// programs at once perhaps, and any of them may be killed halfway: `check` tells a record from what is left of two.
		struct Record {
			uint64_t file = 0;
			uint64_t contents = 0;
			uint64_t check = 0;

			static uint64_t checkOf(const uint64_t file, const uint64_t contents) {
				ContentHash h;
				h.word(0x46494C4553454E31ull);
				h.word(file);
				h.word(contents);
				return h.result();
			}
			bool whole() const { return check == checkOf(file, contents); }
		};
		// Files that are gone or were written since stay in the table: past this many bytes it is begun anew.
		constexpr uintmax_t kMost = 8u << 20;
		// One written this lately may be written again within the step its time is told by: read each run till it is older.
		constexpr auto kSettled = std::chrono::seconds(10);
	}

	struct Table::Impl {
		struct Known {
			std::mutex mutex;
			uint64_t file = 0; // as it was when read; 0 not read
			uint64_t contents = 0;
		};
		std::filesystem::path path;
		std::mutex mutex; // over all below
		std::unordered_map<std::string, std::shared_ptr<Known>> asked;
		std::unordered_map<uint64_t, uint64_t> kept;
		std::ofstream out;
		std::atomic<uint64_t> read{ 0 };
	};

	Table::Table(std::filesystem::path known) : mImpl(new Impl) {
		mImpl->path = std::move(known);
		std::error_code ec;
		std::filesystem::create_directories(mImpl->path.parent_path(), ec);
		if (std::filesystem::file_size(mImpl->path, ec) > kMost && !ec) {
			std::filesystem::remove(mImpl->path, ec);
		}
		std::ifstream in(mImpl->path, std::ios::binary);
		const std::string bytes{ std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
		for (size_t at = 0; at + sizeof(Record) <= bytes.size();) {
			Record record;
			std::memcpy(&record, bytes.data() + at, sizeof(Record));
			if (record.whole()) {
				mImpl->kept[record.file] = record.contents;
				at += sizeof(Record);
			}
			else {
				++at; // one cut short: the next begins anywhere after it
			}
		}
		if (!bytes.empty()) {
			in.close();
			BinaryCache::used(mImpl->path.string());
		}
	}

	Table::~Table() { delete mImpl; }

	uint64_t Table::read() const { return mImpl->read; }

	uint64_t Table::of(const std::string_view path) {
		std::shared_ptr<Impl::Known> known;
		{
			std::lock_guard lock(mImpl->mutex);
			auto& one = mImpl->asked[std::string(path)];
			if (!one) {
				one = std::make_shared<Impl::Known>();
			}
			known = one;
		}
		const auto file = FileSystem::resolve(path);
		std::error_code noSize;
		std::error_code noTime;
		const auto size = std::filesystem::file_size(file, noSize);
		const auto written = std::filesystem::last_write_time(file, noTime);
		if (noSize || noTime) {
			return 0;
		}
		const auto place = file.lexically_normal().generic_u8string();
		ContentHash h;
		h.bytes(place.data(), place.size());
		h.value(static_cast<uint64_t>(size));
		h.value(static_cast<int64_t>(written.time_since_epoch().count()));
		const uint64_t as = h.result();

		std::lock_guard one(known->mutex);
		if (known->file == as) {
			return known->contents;
		}
		{
			std::lock_guard lock(mImpl->mutex);
			if (const auto found = mImpl->kept.find(as); found != mImpl->kept.end()) {
				known->file = as;
				known->contents = found->second;
				return known->contents;
			}
		}
		const auto bytes = FileSystem::readBytes(path);
		if (bytes.empty()) {
			return 0;
		}
		mImpl->read.fetch_add(1, std::memory_order_relaxed);
		ContentHash all;
		all.bytes(bytes.data(), bytes.size());
		known->contents = all.result();
		// What was read is not what was looked at, if it was written meanwhile: asked anew next time.
		known->file = bytes.size() == size ? as : 0;
		if (known->file && std::filesystem::file_time_type::clock::now() - written > kSettled) {
			const Record record{ as, known->contents, Record::checkOf(as, known->contents) };
			std::lock_guard lock(mImpl->mutex);
			if (!mImpl->out.is_open()) {
				mImpl->out.open(mImpl->path, std::ios::binary | std::ios::app);
			}
			// At once and in one piece: whoever is killed leaves the rest of the table whole.
			mImpl->out.write(static_cast<const char*>(static_cast<const void*>(&record)), sizeof(record));
			mImpl->out.flush();
			mImpl->kept[as] = known->contents;
		}
		return known->contents;
	}

	uint64_t of(const std::string_view path) {
		// Named as the cache's other files, so that it goes as they do once nothing reads it.
		static Table& table = *new Table(BinaryCache::path("file_contents", 1));
		return table.of(path);
	}
}

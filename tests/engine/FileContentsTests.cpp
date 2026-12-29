#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include <gtest/gtest.h>

#include "core/FileContents.h"
#include "multithreading/Tasks.h"

// What a file holds, told by a hash that is worked out once while the file stays as it was written (FileContents): by this
// run and by the next.
namespace SFE::EngineTests {
	namespace {
		struct Folder {
			std::filesystem::path path = std::filesystem::temp_directory_path() / "sfe_file_contents_test";
			Folder() {
				std::error_code ec;
				std::filesystem::remove_all(path, ec);
				std::filesystem::create_directories(path, ec);
			}
			~Folder() {
				std::error_code ec;
				std::filesystem::remove_all(path, ec);
			}
			// Written `ago`, so that its time tells it from what is written over it.
			std::string file(const std::string& name, const std::string& text, const std::chrono::seconds ago = std::chrono::hours(1)) const {
				const auto to = path / name;
				std::ofstream(to, std::ios::binary) << text;
				std::filesystem::last_write_time(to, std::filesystem::file_time_type::clock::now() - ago);
				return to.string();
			}
			std::filesystem::path table() const { return path / "known.bin"; }
		};
	}

	TEST(FileContents, IsReadOnceAndKnownToTheNextRun) {
		const Folder folder;
		const auto one = folder.file("one", "what is in it");
		const auto other = folder.file("other", "something else");
		const auto same = folder.file("same", "what is in it");
		uint64_t hash = 0;
		{
			FileContents::Table table(folder.table());
			hash = table.of(one);
			EXPECT_NE(hash, 0u);
			EXPECT_EQ(table.of(one), hash);
			EXPECT_NE(table.of(other), hash);
			EXPECT_EQ(table.of(same), hash) << "by what is in it, not by where it lies";
			EXPECT_EQ(table.of((folder.path / "none").string()), 0u);
			EXPECT_EQ(table.read(), 3u);
		}
		FileContents::Table next(folder.table());
		EXPECT_EQ(next.of(one), hash);
		EXPECT_EQ(next.of(same), hash);
		EXPECT_EQ(next.read(), 0u) << "read again by the next run";
	}

	TEST(FileContents, WrittenAgainIsReadAgain) {
		const Folder folder;
		const auto file = folder.file("one", "as it was");
		FileContents::Table table(folder.table());
		const auto was = table.of(file);
		folder.file("one", "as it is.", std::chrono::minutes(30)); // as long as it was
		const auto now = table.of(file);
		EXPECT_NE(now, was);
		FileContents::Table next(folder.table());
		EXPECT_EQ(next.of(file), now);
		EXPECT_EQ(next.read(), 0u);
	}

	// Written this very moment, it may be written again before its time tells the two apart: not to be known by the next run.
	TEST(FileContents, WrittenJustNowIsNotKept) {
		const Folder folder;
		const auto file = folder.file("one", "fresh", std::chrono::seconds(0));
		uint64_t hash = 0;
		{
			FileContents::Table table(folder.table());
			hash = table.of(file);
		}
		FileContents::Table next(folder.table());
		EXPECT_EQ(next.of(file), hash);
		EXPECT_EQ(next.read(), 1u);
	}

	// A run killed as it wrote leaves a piece of a record: that one is read again, those before it and after it are not.
	TEST(FileContents, ATableCutShortKeepsWhatIsWhole) {
		const Folder folder;
		const auto first = folder.file("first", "first");
		const auto cut = folder.file("cut", "cut");
		const auto last = folder.file("last", "last");
		{
			FileContents::Table table(folder.table());
			table.of(first);
			table.of(cut);
		}
		std::filesystem::resize_file(folder.table(), std::filesystem::file_size(folder.table()) - 7);
		{
			FileContents::Table table(folder.table());
			table.of(last);
			EXPECT_EQ(table.read(), 1u);
		}
		FileContents::Table next(folder.table());
		EXPECT_NE(next.of(first), 0u);
		EXPECT_NE(next.of(last), 0u);
		EXPECT_EQ(next.read(), 0u);
		EXPECT_NE(next.of(cut), 0u);
		EXPECT_EQ(next.read(), 1u);
	}

	TEST(FileContents, AskedForSideBySideEachIsReadOnce) {
		const Folder folder;
		constexpr size_t kFiles = 40;
		std::vector<std::string> files(kFiles);
		for (size_t i = 0; i < kFiles; ++i) {
			files[i] = folder.file(std::format("file_{}", i), std::format("holds {}", i));
		}
		FileContents::Table table(folder.table());
		std::vector<uint64_t> found(kFiles * 16);
		Tasks::forEach(found.size(), [&](const size_t k) { found[k] = table.of(files[k % kFiles]); }, 1, "File contents test");
		EXPECT_EQ(table.read(), kFiles);
		for (size_t k = 0; k < found.size(); ++k) {
			EXPECT_NE(found[k], 0u);
			EXPECT_EQ(found[k], found[k % kFiles]);
		}
	}
}

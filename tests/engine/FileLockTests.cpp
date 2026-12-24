#include <filesystem>
#include <optional>

#include <gtest/gtest.h>

#include "core/FileLock.h"

namespace SFE::EngineTests {
	TEST(FileLock, IsHeldByOneAtATimeAndLetGoWithItsHolder) {
		const auto dir = std::filesystem::temp_directory_path() / "sfe_file_lock_test";
		std::error_code error;
		std::filesystem::remove_all(dir, error);
		// In a folder there is not yet.
		const auto file = dir / "own" / "run.lock";
		auto first = FileLock::take(file);
		ASSERT_TRUE(first);
		EXPECT_FALSE(FileLock::take(file)) << "held already";
		EXPECT_TRUE(FileLock::take(dir / "own" / "other.lock")) << "another file is another's";
		// Handed on, it is held still; let go, it is anybody's.
		std::optional<FileLock> second(std::move(*first));
		first.reset();
		EXPECT_FALSE(FileLock::take(file));
		second.reset();
		EXPECT_TRUE(FileLock::take(file));
		std::filesystem::remove_all(dir, error);
	}
}

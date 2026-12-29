#include <atomic>
#include <cstdio>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "componentsModule/TransformComponent.h"
#include "logsModule/logger.h"

// What one thread writes while another reads or writes it too: each comes out whole.
namespace SFE::AcrossThreadsTests {
	// A matrix is one the writer set, never the rows of two of them.
	TEST(AcrossThreads, ATransformIsReadWhole) {
		const auto all = [](const float value) {
			Math::Mat4 m{ 1.f };
			for (int column = 0; column < 4; ++column) {
				m[column] = Math::Vec4(value, value, value, value);
			}
			return m;
		};
		TransformComponent transform(0);
		transform.setTransform(all(0.f));
		std::atomic<bool> done{ false };
		std::thread writer([&] {
			for (int turn = 0; turn < 200000; ++turn) {
				transform.setTransform(all(static_cast<float>(turn & 1)));
			}
			done = true;
		});
		size_t torn = 0;
		while (!done) {
			const auto m = transform.getTransform();
			for (int column = 0; column < 4; ++column) {
				for (int row = 0; row < 4; ++row) {
					torn += m[column][row] != m[0][0];
				}
			}
			const auto at = transform.getPos(true);
			torn += at.x != at.y || at.y != at.z;
			const auto ahead = transform.getForward();
			torn += ahead.x != ahead.y || ahead.y != ahead.z;
		}
		writer.join();
		EXPECT_EQ(torn, 0u);
	}

	// A line logged says what it was given, whatever the other threads log.
	TEST(AcrossThreads, ALineLoggedIsItsOwn) {
#ifdef _WIN32
		GTEST_SKIP() << "the log goes to the debugger there, where a test does not hear it";
#else
		constexpr int kThreads = 8, kLines = 200;
		testing::internal::CaptureStderr();
		{
			std::vector<std::thread> threads;
			for (int t = 0; t < kThreads; ++t) {
				threads.emplace_back([t] {
					const std::string word(40, static_cast<char>('a' + t));
					for (int line = 0; line < kLines; ++line) {
						LogsModule::Logger::LOG_INFO("said %d %d %s", t, line, word.c_str());
					}
				});
			}
			for (auto& thread : threads) {
				thread.join();
			}
		}
		std::istringstream said(testing::internal::GetCapturedStderr());
		std::set<std::string> lines;
		for (std::string line; std::getline(said, line);) {
			if (const auto from = line.find("said "); from != std::string::npos) {
				lines.insert(line.substr(from));
			}
		}
		for (int t = 0; t < kThreads; ++t) {
			for (int line = 0; line < kLines; ++line) {
				const auto one = "said " + std::to_string(t) + " " + std::to_string(line) + " " + std::string(40, static_cast<char>('a' + t));
				ASSERT_TRUE(lines.contains(one)) << one;
			}
		}
#endif
	}
}

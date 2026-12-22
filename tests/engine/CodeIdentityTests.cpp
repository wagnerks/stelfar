#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

#include <gtest/gtest.h>

// The build's step that says which code decides a piece of work (core/code_identity.cmake), run over a small tree of
// sources of the test's own.
namespace SFE::EngineTests {
	namespace {
		namespace fs = std::filesystem;

		class Tree {
		public:
			Tree() : mDir(fs::temp_directory_path() / ("sfe_code_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
				put("app/World.cpp", "#include \"World.h\"\n#include \"Soil.h\"\n#include \"drawn/Look.h\"\nint a = 1;\n");
				put("app/World.h", "// A world.\n#pragma once\n");
				put("app/Soil.h", "#pragma once\nfloat soil();\n");
				put("app/Soil.cpp", "#include \"Soil.h\"\nstatic float& kClay = Mine::value(\"Soil\", \"clay\", 1.f);\n");
				put("app/Other.cpp", "static float& kLoud = Params::value(\"Sound\", \"loud\", 1.f);\n");
				put("else/drawn/Look.h", "int look = 1;\n");
			}
			~Tree() {
				std::error_code ec;
				fs::remove_all(mDir, ec);
			}

			void put(const std::string& path, const std::string& text) const {
				fs::create_directories((mDir / path).parent_path());
				std::ofstream(mDir / path, std::ios::binary | std::ios::trunc) << text;
			}

			// The file the step writes, empty where it fails.
			std::string written(const std::string& groups = {}) const {
				const auto dir = mDir.generic_string();
				put("settings.cmake", "set(NAME world)\nset(OUT [==[" + dir + "/out.cpp]==])\nset(ROOTS [==[" + dir + "/app/World.cpp]==])\nset(FOLLOW [==["
					+ dir + "/app/]==])\nset(INCLUDES [==[" + dir + "/app;" + dir + "/else]==])\nset(GROUPS [==[" + groups + "]==])\nset(READERS Mine)\nset(SALT s)\n");
				auto run = std::string("\"") + SFE_ENGINE_TESTS_CMAKE + "\" \"-DSETTINGS=" + dir + "/settings.cmake\" -P \""
					+ SFE_ENGINE_TESTS_CODE_IDENTITY + "\"";
#ifdef _WIN32
				run = "\"" + run + " 2>nul\""; // cmd takes the outer quotes off
#else
				run += " 2>/dev/null";
#endif
				if (std::system(run.c_str()) != 0) {
					return {};
				}
				std::ostringstream text;
				text << std::ifstream(mDir / "out.cpp", std::ios::binary).rdbuf();
				return text.str();
			}
			fs::path dir() const { return mDir; }

		private:
			fs::path mDir;
		};
	}

	TEST(CodeIdentity, ChangesWithTheCodeThatDecidesAndNoOther) {
		const Tree tree;
		const auto before = tree.written();
		ASSERT_FALSE(before.empty());
		EXPECT_NE(before.find("\"Soil\""), std::string::npos) << "the group of numbers its code reads is not named:\n" << before;
		EXPECT_EQ(before.find("\"Sound\""), std::string::npos) << "a group only other code reads is named";

		// Neither what it does not include, nor what lies outside what is followed, nor a comment, nor a line's ending.
		tree.put("app/Other.cpp", "int other = 2;\n");
		tree.put("else/drawn/Look.h", "int look = 2;\n");
		tree.put("app/World.h", "// The world.\r\n#pragma once\r\n");
		const auto made = fs::last_write_time(tree.dir() / "out.cpp");
		EXPECT_EQ(tree.written(), before);
		EXPECT_EQ(fs::last_write_time(tree.dir() / "out.cpp"), made) << "written again with nothing changed: it would be compiled again";

		// Its own code, and that of a header's .cpp it only calls.
		tree.put("app/Soil.cpp", "#include \"Soil.h\"\nstatic float& kClay = Mine::value(\"Soil\", \"clay\", 2.f);\n");
		const auto soil = tree.written();
		EXPECT_NE(soil, before);
		tree.put("app/World.h", "#pragma once\nstruct World {};\n");
		EXPECT_NE(tree.written(), soil);
	}

	// Numbers of a group made up as the program runs: the build asks for it to be named, and names it as told.
	TEST(CodeIdentity, AGroupNotNamedInPlaceMustBeTold) {
		const Tree tree;
		tree.put("app/Soil.cpp", "#include \"Soil.h\"\nvoid bound(const char* group) { Params::bind(group, \"clay\", gClay); }\n");
		EXPECT_TRUE(tree.written().empty());
		EXPECT_NE(tree.written(tree.dir().generic_string() + "/app/Soil.cpp;Soil *").find("\"Soil *\""), std::string::npos);
	}
}

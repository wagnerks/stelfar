#pragma once

#include <filesystem>
#include <json/value.h>
#include <string>
#include <string_view>

namespace SFE {
	class FileSystem {
	public:
		static void setRoot(std::string_view path);
		static const std::filesystem::path& root();
		/// @brief Where what the runs keep between them goes (BinaryCache, compiled shaders): the folder cache/ under the
		/// root; where `cache` there is a file, the folder that file names (from the root, unless whole). So several
		/// checkouts of one application share one: every file in it is named by all it was made from.
		static const std::filesystem::path& cacheRoot();
		/// @brief Where the engine's own assets are -- shaders, fonts, the stand-in textures.
		/// A game's content root is searched first and this one is the fallback, so a game may
		/// override any of them by putting a file of the same name in its own content.
		static void setEngineRoot(std::string_view path);
		static const std::filesystem::path& engineRoot();
		static std::filesystem::path resolve(std::string_view path);
		static std::filesystem::path executableDir();
		static std::filesystem::path guessContentRoot(std::string_view exeDir = {});

		static bool isFileExists(std::string_view path);
		static bool createDirectories(std::string_view path);
		// A text file, its lines ended by "\n" alone; false (and said in the log) where it does not read.
		static bool readFile(std::string_view path, std::string& file);
		// Any file's bytes as they lie on the disk; empty where it does not read.
		static std::string readBytes(std::string_view path);
		static bool writeFile(std::string_view path, std::string& file);

		static bool readJson(std::string_view path, Json::Value& root, bool withComments = false);
		static bool writeJson(std::string_view path, const Json::Value& root);
		static Json::Value readJson(std::string_view path, bool withComments = false);

	private:
		inline static std::filesystem::path sRoot{};
		inline static std::filesystem::path sCacheRoot{};
		inline static std::filesystem::path sEngineRoot{};
	};
}

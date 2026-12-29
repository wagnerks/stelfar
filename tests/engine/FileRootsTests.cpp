#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "EngineTestFixture.h"
#include "assetsModule/modelModule/ModelCache.h"
#include "assetsModule/shaderModule/ShaderBase.h"
#include "core/BinaryCache.h"
#include "core/FileSystem.h"
#include "rhi/SpirvCompiler.h"
#include "rhi/SpirvReflect.h"
#include "renderModule/renderPasses/FinalDepthTargets.h"

namespace SFE::EngineTests {
	namespace {
		// An application's root and an engine's behind it, each a folder of its own outside every real one, set as
		// FileSystem's roots for one test and put back as they were when it ends. Nothing else reads the roots meanwhile:
		// no frame runs inside these tests, and the workers are idle before the roots change and before they go back.
		class TempRoots {
		public:
			TempRoots() : mWasRoot(FileSystem::root()), mWasEngine(FileSystem::engineRoot()),
				mDir(std::filesystem::temp_directory_path()
					/ ("sfe_file_roots_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
				Tasks::waitIdle();
				std::filesystem::create_directories(content());
				std::filesystem::create_directories(engine());
				FileSystem::setRoot(content().string());
				FileSystem::setEngineRoot(engine().string());
			}

			~TempRoots() {
				Tasks::waitIdle();
				FileSystem::setRoot(mWasRoot.string());
				FileSystem::setEngineRoot(mWasEngine.string());
				std::error_code ec;
				std::filesystem::remove_all(mDir, ec);
			}

			TempRoots(const TempRoots&) = delete;
			TempRoots& operator=(const TempRoots&) = delete;

			std::filesystem::path content() const { return mDir / "content"; }
			std::filesystem::path engine() const { return mDir / "engine"; }

		private:
			std::filesystem::path mWasRoot;
			std::filesystem::path mWasEngine;
			std::filesystem::path mDir;
		};

		// A file holding just this text, its folder made.
		void put(const std::filesystem::path& file, const std::string& text) {
			std::filesystem::create_directories(file.parent_path());
			std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
		}

		std::string textOf(const std::filesystem::path& file) {
			std::ifstream in(file); // as text, as FileSystem::writeFile writes it
			return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
		}

		// Two spellings of one path compare equal.
		std::string normal(const std::filesystem::path& path) {
			return path.lexically_normal().generic_string();
		}

		std::string expanded(std::string_view path) {
			return ShaderModule::ShaderBase::loadShaderCode(path);
		}

		// What a preprocessor keeps of an expanded shader's includes: each file's text at its first guard (SFE_INCLUDED_n)
		// not left out, none at the rest, the guards' own lines gone; every other line as it is (these files have no #if
		// of their own).
		std::string taken(const std::string& text) {
			std::set<std::string> defined;
			std::vector<bool> active{ true };
			std::string out;
			std::istringstream in(text);
			std::string line;
			while (std::getline(in, line)) {
				if (line.rfind("#ifndef SFE_INCLUDED_", 0) == 0) {
					active.push_back(active.back() && !defined.contains(line.substr(8)));
				}
				else if (line.rfind("#define SFE_INCLUDED_", 0) == 0) {
					if (active.back()) {
						defined.insert(line.substr(8));
					}
				}
				else if (line == "#endif" && active.size() > 1) {
					active.pop_back();
				}
				else if (active.back()) {
					out += line + "\n";
				}
			}
			return out;
		}
	}

	// A content file stands in for an engine include of the same name, even for an engine shader with the engine's copy
	// beside it; and the RHI's host, which both backends compile from, reads the shader so too.
	TEST(ShaderInclude, AContentFileStandsInForAnEngineInclude) {
		const TempRoots roots;
		put(roots.engine() / "shaders/lit.fs", "#include \"sfe_hook.glsl\"\nlit\n");
		put(roots.engine() / "shaders/sfe_hook.glsl", "engine hook\n");
		put(roots.content() / "shaders/sfe_hook.glsl", "game hook\n");
		EXPECT_EQ(taken(expanded("shaders/lit.fs")), "game hook\nlit\n");
		const auto* host = Engine::instance()->rhi()->host();
		ASSERT_TRUE(host);
		EXPECT_EQ(taken(host->loadShaderSource("shaders/lit.fs")), "game hook\nlit\n");
	}

	// With no content file of its name, an engine include is the engine's, for an engine shader and a content one alike.
	TEST(ShaderInclude, AnEngineIncludeServesWhereNoContentFileStandsIn) {
		const TempRoots roots;
		put(roots.engine() / "shaders/sfe_hook.glsl", "engine hook\n");
		put(roots.engine() / "shaders/lit.fs", "#include \"sfe_hook.glsl\"\nlit\n");
		put(roots.content() / "shaders/own.fs", "#include \"sfe_hook.glsl\"\nown\n");
		EXPECT_EQ(taken(expanded("shaders/lit.fs")), "engine hook\nlit\n");
		EXPECT_EQ(taken(expanded("shaders/own.fs")), "engine hook\nown\n");
	}

	// An include is a line that begins with it, whatever blanks are before it and whatever is after the name; one spoken of in
	// a comment, one with nothing between its quotes and one of another kind stay the lines they are.
	TEST(ShaderInclude, IsALineThatBeginsWithIt) {
		const TempRoots roots;
		put(roots.content() / "shaders/a.glsl", "a\n");
		put(roots.content() / "shaders/b.glsl", "b");
		put(roots.content() / "shaders/own.fs", "\t #include \t\"a.glsl\" // what it is for\r\n// #include \"a.glsl\"\n#include \"\"\n#include <a.glsl>\n"
			"#includes \"a.glsl\"\nint x; #include \"a.glsl\"\n#include \"b.glsl\"");
		EXPECT_EQ(taken(expanded("shaders/own.fs")), "a\n// #include \"a.glsl\"\n#include \"\"\n#include <a.glsl>\n#includes \"a.glsl\"\n"
			"int x; #include \"a.glsl\"\nb\n");
	}

	// Every includer of a name gets the one file, wherever the includer lives, and gets it once: a content shader and
	// the engine library it includes both name the hook, and only the game's copy comes in.
	TEST(ShaderInclude, OneNameIsOneFileForEveryIncluder) {
		const TempRoots roots;
		put(roots.engine() / "shaders/sfe_lib.glsl", "#include \"sfe_hook.glsl\"\nlib\n");
		put(roots.engine() / "shaders/sfe_hook.glsl", "engine hook\n");
		put(roots.content() / "shaders/sfe_hook.glsl", "game hook\n");
		put(roots.content() / "shaders/own.fs", "#include \"sfe_hook.glsl\"\n#include \"sfe_lib.glsl\"\nown\n");
		EXPECT_EQ(taken(expanded("shaders/own.fs")), "game hook\nlib\nown\n");
	}

	// The includer's own folder is the last place looked: what is only beside a shader outside shaders/ is found there,
	// and a file of that name under shaders/, in either root, comes first.
	TEST(ShaderInclude, TheIncludersOwnFolderIsTheLastResort) {
		const TempRoots roots;
		put(roots.content() / "looks/odd.fs", "#include \"odd_part.glsl\"\nodd\n");
		put(roots.content() / "looks/odd_part.glsl", "beside\n");
		EXPECT_EQ(taken(expanded("looks/odd.fs")), "beside\nodd\n");
		put(roots.engine() / "shaders/odd_part.glsl", "shared\n");
		EXPECT_EQ(taken(expanded("looks/odd.fs")), "shared\nodd\n");
	}

	// A path's variant, after '?', is its file with a #define for each NAME=VALUE (a NAME alone 1) right after the #version
	// line, its includes in as ever; the RHI's host reads it so too, and the file without a variant has none of them.
	TEST(ShaderInclude, AVariantDefinesItsNamesAfterTheVersion) {
		const TempRoots roots;
		put(roots.content() / "shaders/turned.fs", "// about it\n  #version 450 core\n#include \"sfe_hook.glsl\"\nbody\n");
		put(roots.content() / "shaders/sfe_hook.glsl", "hook\n");
		const std::string defined = "// about it\n  #version 450 core\n#define SFE_ROUND 1\n#define PLAIN 1\nhook\nbody\n";
		EXPECT_EQ(taken(expanded("shaders/turned.fs?SFE_ROUND=1&PLAIN")), defined);
		const auto* host = Engine::instance()->rhi()->host();
		ASSERT_TRUE(host);
		EXPECT_EQ(taken(host->loadShaderSource("shaders/turned.fs?SFE_ROUND=1&PLAIN")), defined);
		EXPECT_EQ(taken(expanded("shaders/turned.fs")), "// about it\n  #version 450 core\nhook\nbody\n");
	}

	TEST(ShaderInclude, MediaCompositionAndShadowGridCompile) {
		for (const char* path : { "shaders/deferred_shading.fs", "shaders/environment.fs", "shaders/media.fs", "shaders/volumetric.fs", "shaders/volumetric_blur.fs" }) {
			SCOPED_TRACE(path);
			const auto source = expanded(path);
			ASSERT_FALSE(source.empty());
			const auto code = Render::compileSpirv(Render::ShaderStage::Fragment, path, source, {});
			ASSERT_FALSE(code.empty());
			ASSERT_TRUE(Render::reflectSpirv(code).ok);
			EXPECT_FALSE(Render::glslForOpenGl(Render::ShaderStage::Fragment, path, source, {}).empty());
		}
	}

	TEST(ShaderInclude, TransparentMaterialsCompileWithSceneColourAndDepth) {
		for (const char* path : { "shaders/glass.fs", "shaders/glass_bend.fs", "shaders/transmission.fs" }) {
			SCOPED_TRACE(path);
			const auto source = expanded(path);
			ASSERT_FALSE(source.empty());
			const auto code = Render::compileSpirv(Render::ShaderStage::Fragment, path, source, {});
			ASSERT_FALSE(code.empty());
			const auto reflection = Render::reflectSpirv(code);
			ASSERT_TRUE(reflection.ok);
			Render::DescriptorSetLayoutDesc inputs;
			Render::RenderPasses::TransparentLayer::layout(inputs);
			ASSERT_EQ(inputs.bindings.size(), 2u);
			for (const auto& input : inputs.bindings) {
				// Glass leaves the opaque depth to its bend, and that leaves the colour to it.
				if ((std::string_view(path) == "shaders/glass.fs" && input.binding == 12u)
					|| (std::string_view(path) == "shaders/glass_bend.fs" && input.binding == 6u)) {
					continue;
				}
				bool read = false;
				for (const auto& r : reflection.resources) {
					read |= r.used && r.set == 0 && r.binding == input.binding && r.kind == Render::SpirvResourceKind::Texture;
				}
				EXPECT_TRUE(read) << "missing transparent input " << input.binding;
			}
			EXPECT_FALSE(Render::glslForOpenGl(Render::ShaderStage::Fragment, path, source, {}).empty());
		}
	}

	// A file included inside an #if that leaves it out is there for the includes after it, as a preprocessor has it: a part
	// one variant includes first is the others' too.
	TEST(ShaderInclude, AFileIncludedInOneVariantOnlyIsTheOthersToo) {
		const TempRoots roots;
		put(roots.content() / "shaders/sfe_part.glsl", "#ifndef SFE_PART_GLSL\n#define SFE_PART_GLSL\nfloat sfePart() { return 0.5; }\n#endif\n");
		put(roots.content() / "shaders/sfe_other.glsl", "#include \"sfe_part.glsl\"\nfloat sfeOther() { return sfePart(); }\n");
		put(roots.content() / "shaders/cut.fs", "#version 450\n#ifdef SFE_OTHER\n#include \"sfe_other.glsl\"\n#endif\n"
			"#include \"sfe_part.glsl\"\nlayout(location = 0) out vec4 colour;\nvoid main() {\n    colour = vec4(sfePart());\n"
			"#ifdef SFE_OTHER\n    colour += vec4(sfeOther());\n#endif\n}\n");
		for (const char* path : { "shaders/cut.fs", "shaders/cut.fs?SFE_OTHER" }) {
			EXPECT_FALSE(Render::compileSpirv(Render::ShaderStage::Fragment, path, expanded(path), std::filesystem::path{}).empty()) << path;
		}
	}

	// A file that includes itself, through another or not, is cut there.
	TEST(ShaderInclude, AnIncludeRoundIsCut) {
		const TempRoots roots;
		put(roots.content() / "shaders/sfe_a.glsl", "#include \"sfe_b.glsl\"\na\n");
		put(roots.content() / "shaders/sfe_b.glsl", "#include \"sfe_a.glsl\"\nb\n");
		put(roots.content() / "shaders/round.fs", "#include \"sfe_a.glsl\"\nround\n");
		EXPECT_EQ(taken(expanded("shaders/round.fs")), "b\na\nround\n");
	}

	// A file with no #version gets its variant's defines at its top, one whose #version is its last line after it.
	TEST(ShaderInclude, AVariantOfAFileWithoutAVersionLineDefinesAtTheTop) {
		const TempRoots roots;
		put(roots.content() / "shaders/part.glsl", "a\nb\n");
		EXPECT_EQ(expanded("shaders/part.glsl?X=2"), "#define X 2\na\nb\n");
		put(roots.content() / "shaders/bare.fs", "#version 450");
		EXPECT_EQ(expanded("shaders/bare.fs?X"), "#version 450\n#define X 1\n");
	}

	// A write lands under the application's root even where only the engine has the path, its folder made; the engine's
	// file stays as it was, and the next read finds the application's copy in front of it.
	TEST(FileSystem, AWriteLandsUnderTheRootWhereOnlyTheEngineHasThePath) {
		const TempRoots roots;
		put(roots.engine() / "notes/said.txt", "engine\n");
		ASSERT_EQ(normal(FileSystem::resolve("notes/said.txt")), normal(roots.engine() / "notes/said.txt"))
			<< "a read does not find the engine's file behind the root";
		std::string text = "game\n";
		ASSERT_TRUE(FileSystem::writeFile("notes/said.txt", text));
		EXPECT_EQ(textOf(roots.content() / "notes/said.txt"), "game\n");
		EXPECT_EQ(textOf(roots.engine() / "notes/said.txt"), "engine\n") << "the engine's file was written over";
		std::string read;
		ASSERT_TRUE(FileSystem::readFile("notes/said.txt", read));
		EXPECT_EQ(read, "game\n");
	}

	// A JSON file as any other: under the root, the engine's left as it was.
	TEST(FileSystem, JsonIsWrittenUnderTheRoot) {
		const TempRoots roots;
		put(roots.engine() / "notes/said.json", "{\"by\": \"engine\"}\n");
		Json::Value said;
		said["by"] = "game";
		ASSERT_TRUE(FileSystem::writeJson("notes/said.json", said));
		EXPECT_EQ(FileSystem::readJson((roots.content() / "notes/said.json").string())["by"].asString(), "game");
		EXPECT_EQ(FileSystem::readJson((roots.engine() / "notes/said.json").string())["by"].asString(), "engine");
	}

	// A folder is made under the root, not found among the engine's and taken as made.
	TEST(FileSystem, AFolderIsMadeUnderTheRoot) {
		const TempRoots roots;
		std::filesystem::create_directories(roots.engine() / "made/here");
		ASSERT_TRUE(FileSystem::createDirectories("made/here"));
		EXPECT_TRUE(std::filesystem::is_directory(roots.content() / "made/here"));
	}

	// Reads still look behind the root: a file only the engine has is read from the engine's folder, and nothing is made
	// under the root for it.
	TEST(FileSystem, AReadFallsBackToTheEngine) {
		const TempRoots roots;
		put(roots.engine() / "only.txt", "engine\n");
		std::string read;
		ASSERT_TRUE(FileSystem::readFile("only.txt", read));
		EXPECT_EQ(read, "engine\n");
		EXPECT_FALSE(std::filesystem::exists(roots.content() / "only.txt"));
	}

	// A cache is the application's own: its file is named under the root, written and read there, though the engine's
	// folder holds one of that name, which is left as it was.
	TEST(FileSystem, TheCacheIsUnderTheRoot) {
		const TempRoots roots;
		put(roots.engine() / "cache/test_0000000000001234.bin", "engine");
		const auto file = BinaryCache::path("test", 0x1234);
		ASSERT_EQ(normal(file), normal(roots.content() / "cache/test_0000000000001234.bin"));
		{
			BinaryCache::Writer writer(file);
			writer.value(uint32_t{ 7 });
			ASSERT_TRUE(writer.commit());
		}
		uint32_t read = 0;
		{
			BinaryCache::Reader reader(file);
			reader.value(read);
			EXPECT_TRUE(static_cast<bool>(reader));
		}
		EXPECT_EQ(read, 7u);
		EXPECT_EQ(textOf(roots.engine() / "cache/test_0000000000001234.bin"), "engine");
	}

	// Of one name the last few made or used stay, and what is of another name is not touched.
	TEST(BinaryCache, KeepsTheNewestOfAName) {
		const TempRoots roots;
		const auto now = std::filesystem::file_time_type::clock::now();
		const auto keep = [&](const char* name, const uint64_t key, const int hoursAgo) {
			const auto file = BinaryCache::path(name, key);
			put(file, "kept");
			std::filesystem::last_write_time(file, now - std::chrono::hours(hoursAgo));
			return file;
		};
		const auto oldest = keep("scene_a", 1, 4);
		const auto old = keep("scene_a", 2, 3);
		const auto recent = keep("scene_a", 3, 2);
		const auto other = keep("scene_a_b", 4, 9);

		BinaryCache::used(oldest);
		BinaryCache::keepNewest("scene_a", 2);
		EXPECT_TRUE(std::filesystem::exists(oldest)) << "just used";
		EXPECT_TRUE(std::filesystem::exists(recent));
		EXPECT_FALSE(std::filesystem::exists(old));
		EXPECT_TRUE(std::filesystem::exists(other)) << "of another name";
	}

	// Two folders with a model of one name each keep it for themselves, though the cache is one: reading either does not
	// make the other's be read anew.
	TEST(ModelCache, TwoRootsOfOneCacheKeepAModelEach) {
		using namespace AssetsModule;
		const TempRoots roots;
		const std::string name = "models/same_name.gltf";
		const auto first = roots.engine();
		const auto second = roots.engine().parent_path() / "engine2";
		put(first / name, "first");
		put(second / name, "second");
		const auto keep = [&](const char* node) {
			Tree<MeshObject3D> meshes;
			meshes.value.nodeName = node;
			ModelCache::write(name, meshes, Armature{}, {}, { ModelCache::source(name) });
		};
		const auto kept = [&]() -> std::string {
			Tree<MeshObject3D> meshes;
			Armature armature;
			std::vector<Animation> animations;
			return ModelCache::read(name, meshes, armature, animations) ? meshes.value.nodeName : "none";
		};

		keep("first's");
		FileSystem::setEngineRoot(second.string());
		EXPECT_EQ(kept(), "none") << "another folder's model taken for this one's";
		keep("second's");
		EXPECT_EQ(kept(), "second's");
		FileSystem::setEngineRoot(first.string());
		EXPECT_EQ(kept(), "first's") << "written over by the other folder's";
	}

	// A checkout beside another, with no cache of its own: `cache` there is a file with the other's folder in it.
	TEST(FileRoots, ACheckoutTakesTheCacheItsFileNames) {
		const TempRoots roots;
		const auto other = roots.content().parent_path() / "other/cache";
		EXPECT_EQ(normal(FileSystem::cacheRoot()), normal(roots.content() / "cache"));

		put(roots.content() / "cache", "../other/cache\n");
		FileSystem::setRoot(roots.content().string());
		EXPECT_EQ(normal(FileSystem::cacheRoot()), normal(roots.content() / "cache.own")) << "the other is not there";

		std::filesystem::create_directories(other);
		FileSystem::setRoot(roots.content().string());
		EXPECT_EQ(normal(BinaryCache::path("some", 1)), normal(other / "some_0000000000000001.bin"));
		put(roots.content() / "cache", normal(other) + "\r\n");
		FileSystem::setRoot(roots.content().string());
		EXPECT_EQ(normal(FileSystem::cacheRoot()), normal(other)) << "a whole path";

		// Another root has its own.
		FileSystem::setRoot(roots.engine().string());
		EXPECT_EQ(normal(FileSystem::cacheRoot()), normal(roots.engine() / "cache"));
	}

	// What no run has read for days goes, and not before the marking of what is read has gone on for as long.
	TEST(BinaryCache, WhatIsReadStaysAndTheRestGoes) {
		const TempRoots roots;
		const auto read = BinaryCache::path("texture", 1);
		const auto left = BinaryCache::path("model", 2);
		const auto fresh = BinaryCache::path("model", 3);
		const auto now = std::filesystem::file_time_type::clock::now();
		const auto daysAgo = [&](const int days) { return now - std::chrono::hours(24 * days); };
		for (const auto& file : { read, left, fresh }) {
			put(file, "kept");
		}
		std::filesystem::last_write_time(read, daysAgo(30));
		std::filesystem::last_write_time(left, daysAgo(30));

		EXPECT_EQ(BinaryCache::dropUnused(7.f), 0u) << "none was marked before";
		EXPECT_EQ(BinaryCache::dropUnused(7.f), 0u) << "marked since today";
		EXPECT_TRUE(std::filesystem::exists(left));

		std::filesystem::last_write_time(roots.content() / "cache/marked_since", daysAgo(8));
		EXPECT_TRUE(static_cast<bool>(BinaryCache::Reader(read)));
		EXPECT_EQ(BinaryCache::dropUnused(7.f), 4u);
		EXPECT_TRUE(std::filesystem::exists(read)) << "read today";
		EXPECT_TRUE(std::filesystem::exists(fresh)) << "made today";
		EXPECT_FALSE(std::filesystem::exists(left));
	}

	// Compiled SPIR-V is kept with the application's other caches, under its root, not among the engine's shaders.
	TEST(FileSystem, CompiledShadersAreCachedUnderTheRoot) {
		const TempRoots roots;
		const auto* host = Engine::instance()->rhi()->host();
		ASSERT_TRUE(host);
		EXPECT_EQ(normal(host->shaderCacheDir()), normal(roots.content() / "cache/spirv"));
	}

	// A file's bytes as they lie on the disk: a text file read as such loses its line ends' returns and all past the first
	// byte 26, which is how every PNG begins.
	TEST(FileRoots, AFilesBytesAreReadWhole) {
		const auto file = std::filesystem::temp_directory_path()
			/ ("sfe_bytes_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".bin");
		const std::string bytes("\x89PNG\r\n\x1a\n\0after", 14);
		std::ofstream(file, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
		EXPECT_EQ(FileSystem::readBytes(file.string()), bytes);
		std::filesystem::remove(file);
		EXPECT_EQ(FileSystem::readBytes(file.string()), "") << "none there";
	}
}

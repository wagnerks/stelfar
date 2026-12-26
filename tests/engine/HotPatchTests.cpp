// The hot patcher (hotPatchModule/Patcher.h) on this very test program: hotPatch/Subject.cpp is linked in as version 1,
// and its versions 2 and 3, compiled on their own (engine_tests_hot_patch_v*), are patched in while it runs -- 3 from a
// copy of the file in another folder, as another checkout's object file out of a shared compiler's cache is.
#include <gtest/gtest.h>

#include "hotPatchModule/ObjectFile.h"
#include "hotPatchModule/Patcher.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>
#include <thread>

#ifdef _WIN32

int hotPatchTestSide(int value) {
	return value * 1000 + 1;
}

int hotPatchAnswer();
int hotPatchCount();
int hotPatchLocal();
int (*hotPatchPointer())();
void hotPatchNothing();
int hotPatchThrows(int x);
int hotPatchCatches();
int hotPatchCatchOwn();
int hotPatchThreadLocal();
const char* hotPatchAdded();
int hotPatchSwitch(int k);
const char* hotPatchText();
int hotPatchTable(int i);
int hotPatchCallsNew();
int hotPatchCross();
struct HotPatchBase;
HotPatchBase* hotPatchMake();
int hotPatchVirtual(const HotPatchBase& object);
std::function<int()> hotPatchLambda();
const std::string& hotPatchThreadText();
int hotPatchKindOf(int which);
int hotPatchKindInlined();
int hotPatchOwnKind();
extern int gHotPatchTouched;
extern int gHotPatchLocalsMade;
extern int gHotPatchKinds;
extern int gHotPatchOwnKinds;

namespace {
	using SFE::HotPatch::Patcher;
	using SFE::HotPatch::Report;

	std::filesystem::path versionObject(int version) {
		return std::filesystem::path(SFE_HOT_PATCH_OBJECTS) / ("engine_tests_hot_patch_v" + std::to_string(version) + ".dir")
			/ SFE_HOT_PATCH_CONFIG / "Subject.obj";
	}

	// The program's own Subject.obj, which a version is a new build of.
	int subjectModule(const Patcher& patcher) {
		const auto& modules = patcher.modules();
		for (size_t i = 0; i < modules.size(); ++i) {
			if (modules[i].object.filename() == "Subject.obj" && modules[i].object.string().find("engine_tests.dir") != std::string::npos) {
				return static_cast<int>(i);
			}
		}
		return -1;
	}

	// The name an object file has its anonymous namespace under.
	std::string anonymousOf(const std::filesystem::path& object) {
		SFE::HotPatch::ObjectFile file;
		std::string error;
		EXPECT_TRUE(file.read(object, error)) << error;
		return file.anonymous;
	}

	bool changed(const Report& report, const std::string& name) {
		return std::find(report.changed.begin(), report.changed.end(), name) != report.changed.end();
	}

	std::string lines(const Report& report) {
		std::string text;
		for (const auto& e : report.errors) {
			text += "error: " + e + "\n";
		}
		for (const auto& w : report.warnings) {
			text += "warning: " + w + "\n";
		}
		return text;
	}

	// Patches in a version, putting it in again for as long as a thread is at the start of one of its functions.
	bool patchIn(Patcher& patcher, int version, Report& report) {
		auto patch = patcher.prepare({ { versionObject(version), subjectModule(patcher) } }, report);
		if (!patch) {
			return false;
		}
		for (int attempt = 0; attempt < 1000; ++attempt) {
			if (patcher.apply(*patch, report) == Patcher::Applied::Done) {
				return true;
			}
			std::this_thread::yield();
		}
		report.error("a thread stayed at the start of a function to be patched");
		return false;
	}

	Patcher& patcher() {
		static Patcher instance;
		static const bool opened = [] {
			std::string error;
			const bool ok = instance.open(error);
			EXPECT_TRUE(ok) << error;
			return ok;
		}();
		(void)opened;
		return instance;
	}
}

TEST(HotPatch, ReadsTheProgramItRunsIn) {
	Patcher& p = patcher();
	ASSERT_TRUE(p.isOpen());
	EXPECT_GE(subjectModule(p), 0) << "Subject.obj is not among the program's object files";
	// The engine's own object files, out of its library, which keeps their paths from its own folder.
	const auto& modules = p.modules();
	EXPECT_TRUE(std::any_of(modules.begin(), modules.end(), [](const Patcher::Module& m) {
		return m.key == "Stelfar:Patcher.obj" && std::filesystem::exists(m.object);
	})) << "the engine library's Patcher.obj is not found";
	EXPECT_TRUE(std::filesystem::exists(versionObject(2))) << versionObject(2);
}

// What the versions compiled elsewhere are for: without it the tests below would not try an object file of another checkout.
TEST(HotPatch, AFileCompiledElsewhereHasAnotherAnonymousNamespace) {
	Patcher& p = patcher();
	ASSERT_TRUE(p.isOpen());
	ASSERT_GE(subjectModule(p), 0);
	const std::string own = anonymousOf(p.modules()[subjectModule(p)].object);
	ASSERT_FALSE(own.empty());
	for (const int version : { 3, 5 }) {
		const std::string elsewhere = anonymousOf(versionObject(version));
		EXPECT_FALSE(elsewhere.empty()) << version;
		EXPECT_NE(elsewhere, own) << version;
	}
}

TEST(HotPatch, RefusesAnObjectAskingForAFunctionNowhere) {
	Patcher& p = patcher();
	ASSERT_TRUE(p.isOpen());
	const int before = hotPatchAnswer();
	Report report;
	auto patch = p.prepare({ { versionObject(4), subjectModule(p) } }, report);
	EXPECT_FALSE(patch);
	EXPECT_FALSE(report.ok);
	EXPECT_NE(lines(report).find("hotPatchMissing"), std::string::npos) << lines(report);
	EXPECT_EQ(hotPatchAnswer(), before);
}

TEST(HotPatch, RefusesToMakeAStaticOfTheProgramsAgain) {
	Patcher& p = patcher();
	ASSERT_TRUE(p.isOpen());
	EXPECT_EQ(hotPatchOwnKind(), 7);
	Report report;
	auto patch = p.prepare({ { versionObject(5), subjectModule(p) } }, report);
	EXPECT_FALSE(patch) << "a static of the program's whose guard is not found is not to be made again";
	EXPECT_FALSE(report.ok);
	EXPECT_NE(lines(report).find("ownKind"), std::string::npos) << lines(report);
	EXPECT_EQ(hotPatchOwnKind(), 7);
	EXPECT_EQ(gHotPatchOwnKinds, 0);
}

TEST(HotPatch, PutsNewCodeInAndKeepsWhatTheOldHeld) {
	Patcher& p = patcher();
	ASSERT_TRUE(p.isOpen());
	ASSERT_EQ(hotPatchAnswer(), 1) << "run once a process: the patches stay";

	// Version 1 as it runs: what the patch is to keep.
	EXPECT_EQ(hotPatchCount(), 1);
	EXPECT_EQ(hotPatchCount(), 2);
	EXPECT_EQ(hotPatchCount(), 3);
	EXPECT_EQ(hotPatchLocal(), 101);
	EXPECT_EQ(hotPatchLocal(), 201);
	EXPECT_EQ(gHotPatchLocalsMade, 1);
	EXPECT_EQ(hotPatchThreadText(), "made by version 1");
	const auto pointer = hotPatchPointer();
	EXPECT_EQ(pointer(), 7);
	hotPatchNothing();
	EXPECT_EQ(gHotPatchTouched, 0);
	EXPECT_EQ(hotPatchThreadLocal(), 1001);
	EXPECT_STREQ(hotPatchAdded(), "");
	EXPECT_EQ(hotPatchSwitch(3), 133);
	EXPECT_STREQ(hotPatchText(), "one");
	EXPECT_EQ(hotPatchTable(2), 13);
	EXPECT_EQ(hotPatchCallsNew(), 0);
	EXPECT_EQ(hotPatchCross(), 1001);
	HotPatchBase* object = hotPatchMake();
	EXPECT_EQ(hotPatchVirtual(*object), 11);
	const std::function<int()> lambda = hotPatchLambda();
	EXPECT_EQ(lambda(), 5);
	EXPECT_EQ(hotPatchCatchOwn(), 1);
	EXPECT_EQ(hotPatchKindOf(0), 0);
	EXPECT_EQ(hotPatchKindOf(1), 1);
	EXPECT_EQ(hotPatchKindInlined(), 2);
	EXPECT_EQ(gHotPatchKinds, 3);

	// Another thread calling the patched functions all the while.
	std::atomic<bool> stop{ false };
	std::atomic<int> seen{ 0 };
	std::thread caller([&] {
		while (!stop) {
			seen = hotPatchAnswer() + hotPatchSwitch(1) * 0;
			hotPatchNothing();
		}
	});

	Report report;
	const bool patched = patchIn(p, 2, report);
	EXPECT_TRUE(patched) << lines(report);
	if (patched) {
		EXPECT_EQ(hotPatchAnswer(), 2);
		EXPECT_EQ(hotPatchCount(), 13) << "the counter is to go on from 3";
		EXPECT_EQ(hotPatchLocal(), 302) << "the vector is to be the same one, made once";
		EXPECT_EQ(gHotPatchLocalsMade, 2) << "the static added before the vector made, the vector not made again" << lines(report);
		EXPECT_EQ(hotPatchThreadText(), "made by version 1") << "a thread_local of a function goes on, its guard renumbered";
		EXPECT_EQ(pointer(), 14) << "a pointer taken before goes to the new code";
		hotPatchNothing();
		EXPECT_EQ(gHotPatchTouched, 2) << "a one-byte function patched";
		EXPECT_EQ(hotPatchThreadLocal(), 2002) << "the thread's own count goes on";
		EXPECT_STREQ(hotPatchAdded(), "added2") << "a new static's initialiser is run";
		EXPECT_EQ(hotPatchSwitch(3), 233);
		EXPECT_EQ(hotPatchSwitch(8), 288);
		EXPECT_EQ(hotPatchSwitch(9), -1);
		EXPECT_STREQ(hotPatchText(), "two");
		EXPECT_EQ(hotPatchTable(2), 23);
		EXPECT_EQ(hotPatchCallsNew(), 15);
		EXPECT_EQ(hotPatchCross(), 2001);
		EXPECT_EQ(hotPatchVirtual(*object), 22) << "an object made before calls the new virtual";
		EXPECT_EQ(lambda(), 10) << "a lambda kept before runs the new body";
		EXPECT_EQ(hotPatchCatches(), 10);
		EXPECT_EQ(hotPatchCatchOwn(), 2);
		EXPECT_FALSE(changed(report, "hotPatchCatchOwn"));
		EXPECT_EQ(hotPatchKindOf(0), 0) << "a template's static, made in the patch where the program calls the function "
			"that makes it: the program's guard of it, the type's number not given anew" << lines(report);
		EXPECT_EQ(hotPatchKindOf(1), 1);
		EXPECT_EQ(hotPatchKindInlined(), 2) << "a template's static made in a function the program has not: its guard "
			"found in the template function" << lines(report);
		EXPECT_EQ(gHotPatchKinds, 3) << "no type's number given again";
		bool caught = false;
		try {
			hotPatchThrows(1);
		}
		catch (const std::runtime_error& e) {
			caught = std::strcmp(e.what(), "thrown by version 2") == 0;
		}
		EXPECT_TRUE(caught) << "an exception thrown in the new code is caught in the old";
		EXPECT_FALSE(report.changed.empty());
		EXPECT_GT(report.kept, 0);
		EXPECT_TRUE(changed(report, "hotPatchAnswer"));
		// Left as they were: the same code, reaching the same table of virtual functions.
		EXPECT_FALSE(changed(report, "hotPatchMake"));
		EXPECT_FALSE(changed(report, "hotPatchVirtual"));
	}
	const auto waitFor = [&](int value) {
		for (int i = 0; i < 2000 && seen != value; ++i) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return seen.load();
	};
	EXPECT_EQ(waitFor(2), 2) << "the other thread runs the new code too";

	// A second patch, compiled elsewhere: on from the first, and every older version jumping straight to the newest.
	Report second;
	const bool again = patchIn(p, 3, second);
	EXPECT_TRUE(again) << lines(second);
	if (again) {
		EXPECT_EQ(hotPatchAnswer(), 3);
		EXPECT_EQ(hotPatchCount(), 23) << "a static of the anonymous namespace is the program's, whatever name that has here";
		EXPECT_EQ(hotPatchLocal(), 403);
		EXPECT_EQ(gHotPatchLocalsMade, 2) << "neither static made again" << lines(second);
		EXPECT_EQ(hotPatchThreadText(), "made by version 1");
		EXPECT_EQ(pointer(), 21);
		EXPECT_EQ(hotPatchThreadLocal(), 3003);
		EXPECT_STREQ(hotPatchAdded(), "added2") << "the first patch's static is the second's";
		EXPECT_EQ(hotPatchCatchOwn(), 3) << "a type of the anonymous namespace thrown by the new code, caught in the old";
		EXPECT_FALSE(changed(second, "hotPatchCatchOwn"));
		EXPECT_EQ(hotPatchVirtual(*object), 33);
		EXPECT_EQ(lambda(), 15);
		EXPECT_STREQ(hotPatchText(), "three");
		EXPECT_EQ(hotPatchKindOf(0), 0);
		EXPECT_EQ(hotPatchKindOf(1), 1);
		EXPECT_EQ(hotPatchKindInlined(), 2);
		EXPECT_EQ(gHotPatchKinds, 3);
		// On from the first patch's code: what it left as it was, and what it made that the second makes the same.
		EXPECT_TRUE(changed(second, "hotPatchAnswer"));
		EXPECT_FALSE(changed(second, "hotPatchMake"));
		EXPECT_FALSE(changed(second, "hotPatchCallsNew"));
		EXPECT_FALSE(changed(second, "hotPatchAdded"));
	}
	EXPECT_EQ(waitFor(3), 3);
	stop = true;
	caller.join();
}

#endif

// What the hot patch test patches (HotPatchTests.cpp): built into engine_tests as version 1, and on its own as 2 and 3
// (engine_tests_hot_patch_v2, _v3), which the test links into itself while it runs; 4 asks for a function nowhere.
// The same file each time, as a rebuild is: its anonymous namespace has one name in all of them.
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef SFE_HOT_PATCH_VERSION
#define SFE_HOT_PATCH_VERSION 1
#endif
#define V SFE_HOT_PATCH_VERSION

int hotPatchTestSide(int value); // in HotPatchTests.cpp

namespace {
	int gCalls = 0;
	const int kTable[] = { 10 * V + 1, 10 * V + 2, 10 * V + 3, 10 * V + 4 };
	int helper() { return V * 7; }
#if V >= 2
	std::string gAdded = std::string("added") + std::to_string(V);
	int newHelper(int x) { return x * 3; }
#endif
}

int gHotPatchTouched = 0;
thread_local int tHotPatchCount = 0;

#if V == 4
int hotPatchMissing();
int hotPatchAnswer() { return hotPatchMissing(); }
#else
int hotPatchAnswer() { return V; }
#endif

// A static the program goes on with: 1, 2, 3 before; 13 after a patch.
int hotPatchCount() {
#if V == 1
	return ++gCalls;
#else
	gCalls += 10;
	return gCalls;
#endif
}

// A function-local static object, constructed once: its calls go on growing across patches.
int hotPatchLocal() {
	static std::vector<int> calls;
	calls.push_back(V);
	return static_cast<int>(calls.size()) * 100 + calls.back();
}

// A function in an anonymous namespace, its address taken before a patch.
int (*hotPatchPointer())() {
	return &helper;
}

// One byte (ret) in version 1.
void hotPatchNothing() {
#if V >= 2
	gHotPatchTouched = V;
#endif
}

int hotPatchThrows(int x) {
	if (x > 0 && V >= 2) {
		throw std::runtime_error("thrown by version " + std::to_string(V));
	}
	return x;
}

int hotPatchCatches() {
	try {
		if (V >= 2) {
			throw V * 5;
		}
	}
	catch (int value) {
		return value;
	}
	return 0;
}

int hotPatchThreadLocal() {
	return ++tHotPatchCount + V * 1000;
}

const char* hotPatchAdded() {
#if V >= 2
	return gAdded.c_str();
#else
	return "";
#endif
}

int hotPatchSwitch(int k) {
	switch (k) {
	case 0: return 100 * V + 0;
	case 1: return 100 * V + 11;
	case 2: return 100 * V + 22;
	case 3: return 100 * V + 33;
	case 4: return 100 * V + 44;
	case 5: return 100 * V + 55;
	case 6: return 100 * V + 66;
	case 7: return 100 * V + 77;
	case 8: return 100 * V + 88;
	default: return -1;
	}
}

const char* hotPatchText() {
	return V == 1 ? "one" : V == 2 ? "two" : "three";
}

int hotPatchTable(int i) {
	return kTable[i & 3];
}

int hotPatchCallsNew() {
#if V >= 2
	return newHelper(5);
#else
	return 0;
#endif
}

int hotPatchCross() {
	return hotPatchTestSide(V);
}

struct HotPatchBase {
	virtual ~HotPatchBase() = default;
	virtual int value() const;
};
struct HotPatchDerived : HotPatchBase {
	int value() const override;
};
int HotPatchBase::value() const { return -V; }
int HotPatchDerived::value() const { return V * 11; }

// An object made before a patch: its virtual calls go to the new code.
HotPatchBase* hotPatchMake() {
	return new HotPatchDerived();
}

int hotPatchVirtual(const HotPatchBase& object) {
	return object.value();
}

// A lambda kept in a std::function before a patch.
std::function<int()> hotPatchLambda() {
	return [] { return V * 5; };
}

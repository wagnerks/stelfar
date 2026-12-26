// What the hot patch test patches (HotPatchTests.cpp): built into engine_tests as version 1, and on its own as 2 and 3
// (engine_tests_hot_patch_v2, _v3), which the test links into itself while it runs; 4 asks for a function nowhere, 5
// makes a static of the program's where the program's guard of it is not found.
// The same file each time, as a rebuild is; 3 and 5 from a copy of it in another folder, as an object file another
// checkout compiled is: their anonymous namespace has another name.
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

// A function-local static object, constructed once: its calls go on growing across patches. Version 2 makes another
// before it, which renumbers the compiler's guard of the vector (by its own count over the function): the vector is
// still made once, the new one made too.
int gHotPatchLocalsMade = 0;
int hotPatchLocal() {
#if V >= 2
	static const int first = (++gHotPatchLocalsMade, V);
	static_cast<void>(first);
#endif
	static std::vector<int> calls = (++gHotPatchLocalsMade, std::vector<int>{});
	calls.push_back(V);
	return static_cast<int>(calls.size()) * 100 + calls.back();
}

// Numbers handed to types from a counter, as ecss::SystemTypeCounter::type<T> hands systems theirs: a static of a
// template function, made once. hotPatchGetKind<T> is as SystemManager::getSystem<T>: version 1 calls hotPatchTypeNumber
// from it, version 2 has it inlined there, so the program's hotPatchGetKind<T> only calls the function that makes the
// static and the patch's makes it itself. The compiler lays an object file's template functions out by their names, so
// the patch's first making of the static is in hotPatchGetKind, as it was in getSystem, before type. The patch is to
// take the program's guard, found in hotPatchTypeNumber, and the numbers stay what they are.
int gHotPatchKinds = 0;
struct HotPatchKindA {};
struct HotPatchKindB {};
struct HotPatchKindC {};
template <class T>
#if V == 1
__declspec(noinline)
#else
__forceinline
#endif
int hotPatchTypeNumber() {
	static const int kind = gHotPatchKinds++;
	return kind;
}
template <class T>
__declspec(noinline) int hotPatchGetKind() {
	return hotPatchTypeNumber<T>();
}
int hotPatchKindOf(int which) {
	return which == 0 ? hotPatchGetKind<HotPatchKindA>() : hotPatchGetKind<HotPatchKindB>();
}

// A template's static which version 2 makes in a function the program does not have: its guard found where the program
// makes it in the template function itself (the compiler leaves that on its own whether or not its calls are inlined).
template <class T>
__forceinline int hotPatchKindInline() {
	static const int kind = gHotPatchKinds++;
	return kind;
}
#if V >= 2
__declspec(noinline) int hotPatchKindVia() {
	return hotPatchKindInline<HotPatchKindC>();
}
int hotPatchKindInlined() {
	return hotPatchKindVia();
}
#else
int hotPatchKindInlined() {
	return hotPatchKindInline<HotPatchKindC>();
}
#endif

// A static of a function of this file's own that the program has from its start (a constant, no guard) and version 5
// makes from a counter: no guard of the program's makes it anywhere, and one of the patch's own would make it again over
// what the program's code reads -- the patch is refused, aloud.
int gHotPatchOwnKinds = 0;
namespace {
	int ownKind() {
#if V == 5
		static volatile int kind = ++gHotPatchOwnKinds;
#else
		static volatile int kind = 7;
#endif
		return kind;
	}
}
int hotPatchOwnKind() {
	return ownKind();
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

// An exception of a type of this file's own, thrown by code every version makes anew and caught by code none changes: the
// new code's type is the old one's.
namespace {
	struct OwnFault {
		int version;
	};
}
__declspec(noinline) void hotPatchThrowOwn() {
	throw OwnFault{ V };
}
int hotPatchCatchOwn() {
	try {
		hotPatchThrowOwn();
	}
	catch (const OwnFault& fault) {
		return fault.version;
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

#if V == 1
// A function's thread_local version 2 takes out: the bits that say a function's thread_locals are made are numbered over
// the file, so those after it are numbered one less from then on ($S2 comes out $S1, this one's in the program).
int hotPatchGone() {
	thread_local int made = hotPatchTestSide(1);
	return ++made;
}
#endif

// A function's thread_local made on each thread, after one version 2 takes out: this thread's text goes on, not made
// again, with its bits numbered anew.
const std::string& hotPatchThreadText() {
	thread_local const std::string text = std::string("made by version ") + std::to_string(V);
	return text;
}

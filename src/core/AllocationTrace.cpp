#include "AllocationTrace.h"

#include <json/value.h>

#if defined(_WIN32)
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <DbgHelp.h>
#include <Psapi.h>
#pragma comment(lib, "dbghelp.lib")

namespace {
	// The process's heaps, everything in them whoever asked (malloc, the driver, the libraries): what is in use, what was
	// given back and is still held from the system, and the sizes most of it is in.
	void writeHeaps(std::FILE* file) {
		HANDLE heaps[256];
		const DWORD count = (std::min)(GetProcessHeaps(256, heaps), DWORD{ 256 });
		for (DWORD i = 0; i < count; ++i) {
			uint64_t used = 0, empty = 0, blocks = 0;
			std::map<uint64_t, uint64_t> sizes;
			PROCESS_HEAP_ENTRY entry{};
			std::vector<uint64_t> found;
			found.reserve(size_t{ 1 } << 23);
			if (!HeapLock(heaps[i])) {
				continue;
			}
			while (HeapWalk(heaps[i], &entry)) {
				if (entry.wFlags & PROCESS_HEAP_ENTRY_BUSY) {
					used += entry.cbData;
					++blocks;
					if (found.size() < found.capacity()) {
						found.push_back(entry.cbData);
					}
				}
				else if (!(entry.wFlags & (PROCESS_HEAP_UNCOMMITTED_RANGE | PROCESS_HEAP_REGION))) {
					empty += entry.cbData;
				}
			}
			HeapUnlock(heaps[i]);
			if (used + empty < (uint64_t{ 1 } << 20)) {
				continue;
			}
			for (const auto size : found) {
				++sizes[size];
			}
			std::vector<std::pair<uint64_t, uint64_t>> most;
			for (const auto& [size, n] : sizes) {
				most.emplace_back(size * n, size);
			}
			std::sort(most.rbegin(), most.rend());
			std::fprintf(file, "heap %lu: %.1f MiB in use in %llu pieces, %.1f MiB given back and kept\n", i, static_cast<double>(used) / 1048576.0,
				static_cast<unsigned long long>(blocks), static_cast<double>(empty) / 1048576.0);
			for (size_t k = 0; k < most.size() && k < 24; ++k) {
				std::fprintf(file, "  %.1f MiB of %llu bytes\n", static_cast<double>(most[k].first) / 1048576.0, static_cast<unsigned long long>(most[k].second));
			}
		}
	}

	// One allocation in every kEvery bytes is written down, at the weight of the bytes it stands for; a large one always.
	// So the counting takes little of its own, and what is held in many small pieces is told as rightly as what is in few.
	constexpr int64_t kEvery = 32 * 1024;
	constexpr int kFrames = 24;
	constexpr size_t kShards = 256;

	// What the table itself is made of: under tInside, or it would come back here.
	template <typename T>
	struct Raw {
		using value_type = T;
		Raw() = default;
		template <typename U>
		Raw(const Raw<U>&) {}
		T* allocate(const size_t n) { return static_cast<T*>(std::malloc(n * sizeof(T))); }
		void deallocate(T* p, size_t) { std::free(p); }
		bool operator==(const Raw&) const { return true; }
	};
	struct Held {
		int64_t bytes = 0;
		uint64_t place = 0;
	};
	struct Place {
		void* frames[kFrames] = {};
		int count = 0;
		int64_t bytes = 0;
		int64_t pieces = 0;
	};
	struct Shard {
		std::mutex mutex;
		std::unordered_map<void*, Held, std::hash<void*>, std::equal_to<>, Raw<std::pair<void* const, Held>>> held;
	};
	struct Tables {
		Shard shards[kShards];
		std::mutex mutex;
		std::unordered_map<uint64_t, Place, std::hash<uint64_t>, std::equal_to<>, Raw<std::pair<const uint64_t, Place>>> places;
		// How many written down fall on each of these: a `delete` of one never written down, nearly all of them, looks here alone.
		std::atomic<uint16_t> marks[1 << 20] = {};
		// Whole pages asked of the system past the heap, by address: given back they are by the stretch, not each by its own.
		std::mutex pagesMutex;
		std::map<uintptr_t, Held, std::less<>, Raw<std::pair<const uintptr_t, Held>>> pages;
	};

	// Never taken down: things are let go of after everything else is.
	Tables& tables() {
		static Tables* made = new (std::malloc(sizeof(Tables))) Tables;
		return *made;
	}

	uint64_t mixed(const void* p) {
		uint64_t h = reinterpret_cast<uintptr_t>(p) >> 4;
		h *= 0x9E3779B97F4A7C15ull;
		return h ^ (h >> 32);
	}

	thread_local int64_t tLeft = 0;
	thread_local bool tInside = false;

	// Written down to the place it is asked from; which place that is.
	__declspec(noinline) uint64_t wroteDown(const int64_t bytes) {
		Place place;
		ULONG hash = 0;
		place.count = CaptureStackBackTrace(3, kFrames, place.frames, &hash);
		uint64_t key = 1469598103934665603ull;
		for (int i = 0; i < place.count; ++i) {
			key = (key ^ reinterpret_cast<uintptr_t>(place.frames[i])) * 1099511628211ull;
		}
		auto& all = tables();
		std::lock_guard lock(all.mutex);
		auto& its = all.places.try_emplace(key, place).first->second;
		its.bytes += bytes;
		++its.pieces;
		return key;
	}

	void struckOut(const Held& was) {
		auto& all = tables();
		std::lock_guard lock(all.mutex);
		auto& place = all.places[was.place];
		place.bytes -= was.bytes;
		--place.pieces;
	}

	__declspec(noinline) void took(void* p, const size_t size) {
		if (!p || tInside) {
			return;
		}
		const bool large = size >= static_cast<size_t>(kEvery);
		if (!large) {
			tLeft -= static_cast<int64_t>(size);
			if (tLeft > 0) {
				return;
			}
		}
		// A large one its own size, a small one the bytes that went by since the last.
		const int64_t bytes = large ? static_cast<int64_t>(size) : kEvery - tLeft;
		if (!large) {
			tLeft = kEvery;
		}
		tInside = true;
		const uint64_t key = wroteDown(bytes);
		auto& all = tables();
		const uint64_t h = mixed(p);
		auto& shard = all.shards[h % kShards];
		{
			std::lock_guard lock(shard.mutex);
			shard.held.insert_or_assign(p, Held{ bytes, key });
		}
		all.marks[(h >> 8) & 0xFFFFF].fetch_add(1, std::memory_order_release);
		tInside = false;
	}

	void letGo(void* p) {
		if (!p || tInside) {
			return;
		}
		auto& all = tables();
		const uint64_t h = mixed(p);
		auto& mark = all.marks[(h >> 8) & 0xFFFFF];
		if (mark.load(std::memory_order_acquire) == 0) {
			return;
		}
		tInside = true;
		Held was;
		{
			auto& shard = all.shards[h % kShards];
			std::lock_guard lock(shard.mutex);
			if (const auto it = shard.held.find(p); it != shard.held.end()) {
				was = it->second;
				shard.held.erase(it);
			}
		}
		if (was.bytes > 0) {
			mark.fetch_sub(1, std::memory_order_release);
			struckOut(was);
		}
		tInside = false;
	}

	// Every module's way to the system's heap, `new`, malloc, the driver and the libraries alike, goes by these: the
	// addresses each module calls are in a table of its own, and are changed there as it is loaded.
	using AllocateFn = LPVOID(WINAPI*)(HANDLE, DWORD, SIZE_T);
	using AllocateAgainFn = LPVOID(WINAPI*)(HANDLE, DWORD, LPVOID, SIZE_T);
	using FreeFn = BOOLEAN(WINAPI*)(HANDLE, DWORD, LPVOID);
	AllocateFn gAllocate = nullptr;
	AllocateAgainFn gAllocateAgain = nullptr;
	FreeFn gFree = nullptr;
	bool gCounting = false;

	LPVOID WINAPI allocate(const HANDLE heap, const DWORD flags, const SIZE_T size) {
		void* p = gAllocate(heap, flags, size);
		took(p, size);
		return p;
	}

	LPVOID WINAPI allocateAgain(const HANDLE heap, const DWORD flags, const LPVOID was, const SIZE_T size) {
		letGo(was);
		void* p = gAllocateAgain(heap, flags, was, size);
		took(p, size);
		return p;
	}

	BOOL WINAPI release(const HANDLE heap, const DWORD flags, const LPVOID p) {
		letGo(p);
		return gFree(heap, flags, p) != 0;
	}

	// Whole pages: a driver and an allocator of its own take them so, past the heap. Only what is given to use is counted,
	// not the addresses put aside.
	using PagesFn = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);
	using FreePagesFn = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD);
	PagesFn gPages = nullptr;
	FreePagesFn gFreePages = nullptr;

	void letGoPages(const uintptr_t from, const uintptr_t to) {
		auto& all = tables();
		std::lock_guard lock(all.pagesMutex);
		for (auto it = all.pages.lower_bound(from); it != all.pages.end() && it->first < to; it = all.pages.erase(it)) {
			struckOut(it->second);
		}
	}

	__declspec(noinline) void tookPages(void* p, const size_t size) {
		const auto from = reinterpret_cast<uintptr_t>(p);
		letGoPages(from, from + size); // asked for twice, given once
		const auto bytes = static_cast<int64_t>(size);
		const uint64_t key = wroteDown(bytes);
		auto& all = tables();
		std::lock_guard lock(all.pagesMutex);
		all.pages.insert_or_assign(from, Held{ bytes, key });
	}

	LPVOID WINAPI pages(const LPVOID at, const SIZE_T size, const DWORD how, const DWORD access) {
		void* p = gPages(at, size, how, access);
		if (p && (how & MEM_COMMIT) && !tInside) {
			tInside = true;
			tookPages(p, size);
			tInside = false;
		}
		return p;
	}

	BOOL WINAPI freePages(const LPVOID p, const SIZE_T size, const DWORD how) {
		if (!tInside && p) {
			tInside = true;
			const auto from = reinterpret_cast<uintptr_t>(p);
			uintptr_t to = from + size;
			MEMORY_BASIC_INFORMATION its{};
			if (size == 0) { // the whole of what was put aside at once, however it lies
				for (to = from; VirtualQuery(reinterpret_cast<void*>(to), &its, sizeof(its)) && its.AllocationBase == p && its.State != MEM_FREE;) {
					to += its.RegionSize;
				}
			}
			letGoPages(from, to);
			tInside = false;
		}
		return gFreePages(p, size, how);
	}

	// The same five by every name they are called by: a library asks one system module or another for them.
	constexpr int kWays = 5;
	void* gWays[kWays][3] = {};
	using AddressOfFn = FARPROC(WINAPI*)(HMODULE, LPCSTR);
	AddressOfFn gAddressOf[2] = {};

	// And whoever asks for the address itself, as the driver does, is given ours.
	FARPROC WINAPI addressOf(HMODULE module, LPCSTR name);

	void* takenOver(const void* way) {
		if (way == reinterpret_cast<void*>(gAddressOf[0]) || way == reinterpret_cast<void*>(gAddressOf[1])) {
			return reinterpret_cast<void*>(&addressOf);
		}
		void* const ours[kWays] = { reinterpret_cast<void*>(&allocate), reinterpret_cast<void*>(&allocateAgain), reinterpret_cast<void*>(&release),
			reinterpret_cast<void*>(&pages), reinterpret_cast<void*>(&freePages) };
		for (int which = 0; which < kWays; ++which) {
			for (const void* its : gWays[which]) {
				if (its == way) {
					return ours[which];
				}
			}
		}
		return nullptr;
	}

	FARPROC WINAPI addressOf(const HMODULE module, const LPCSTR name) {
		const auto its = gAddressOf[0](module, name);
		void* ours = its ? takenOver(reinterpret_cast<void*>(its)) : nullptr;
		return ours ? reinterpret_cast<FARPROC>(ours) : its;
	}

	void takeOver(uint8_t* module) {
		const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
		const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(module + dos->e_lfanew);
		const auto& imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
		if (!imports.VirtualAddress || !imports.Size) {
			return;
		}
		for (auto* from = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(module + imports.VirtualAddress); from->Name; ++from) {
			for (auto* slot = reinterpret_cast<void**>(module + from->FirstThunk); *slot; ++slot) {
				void* its = takenOver(*slot);
				if (!its) {
					continue;
				}
				DWORD was = 0;
				if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &was)) {
					*slot = its;
					VirtualProtect(slot, sizeof(void*), was, &was);
				}
			}
		}
	}

	// What the system tells of a module loaded (winternl.h has no such declaration).
	struct Loaded {
		ULONG flags;
		const void* fullName;
		const void* name;
		void* base;
		ULONG size;
	};
	void CALLBACK onLoaded(const ULONG reason, const Loaded* module, void*) {
		if (reason == 1) { // loaded, its imports found, nothing of it run yet
			takeOver(static_cast<uint8_t*>(module->base));
		}
	}

	// Which file a place in the code is of.
	std::string moduleOf(const void* address) {
		HMODULE module = nullptr;
		char path[MAX_PATH] = {};
		if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(address), &module)
			|| !GetModuleFileNameA(module, path, sizeof(path))) {
			return "?";
		}
		const char* name = std::strrchr(path, '\\');
		return name ? name + 1 : path;
	}

	// The same held by whose it is: the library that asked (the first that is not the system's own, which all ask through),
	// and, of what others hold, the call of the program's own it was asked under. "nobody of ours": from a thread of theirs.
	void writeModules(std::FILE* file, const HANDLE process, const std::vector<Place, Raw<Place>>& places) {
		static constexpr const char* kThrough[] = { "ntdll.dll", "kernelbase.dll", "kernel32.dll", "ucrtbase.dll", "msvcrt.dll", "msvcp_win.dll", "msvcp140.dll", "vcruntime140.dll" };
		const std::string own = moduleOf(reinterpret_cast<const void*>(&moduleOf));
		std::map<std::string, std::pair<int64_t, std::map<std::string, int64_t>>> held;
		for (const auto& place : places) {
			std::string whose;
			std::string under = "nobody of ours";
			for (int k = 0; k < place.count; ++k) {
				const auto module = moduleOf(static_cast<const uint8_t*>(place.frames[k]) - 1);
				if (whose.empty() && std::none_of(std::begin(kThrough), std::end(kThrough), [&](const char* name) { return _stricmp(name, module.c_str()) == 0; })) {
					whose = module;
				}
				if (module == own) {
					alignas(SYMBOL_INFO) char room[sizeof(SYMBOL_INFO) + 512] = {};
					auto* symbol = reinterpret_cast<SYMBOL_INFO*>(room);
					symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
					symbol->MaxNameLen = 500;
					DWORD64 past = 0;
					under = SymFromAddr(process, reinterpret_cast<DWORD64>(place.frames[k]) - 1, &past, symbol) ? symbol->Name : "?";
					break;
				}
			}
			auto& its = held[whose.empty() ? "?" : whose];
			its.first += place.bytes;
			if (whose != own) {
				its.second[under] += place.bytes;
			}
		}
		std::vector<std::pair<int64_t, std::string>> most;
		for (const auto& [name, its] : held) {
			most.emplace_back(its.first, name);
		}
		std::sort(most.rbegin(), most.rend());
		std::fprintf(file, "\nby library\n");
		for (const auto& [bytes, name] : most) {
			if (bytes < (int64_t{ 1 } << 18)) {
				break;
			}
			std::fprintf(file, "%.2f MiB %s\n", static_cast<double>(bytes) / 1048576.0, name.c_str());
			std::vector<std::pair<int64_t, std::string>> calls;
			for (const auto& [call, its] : held[name].second) {
				calls.emplace_back(its, call);
			}
			std::sort(calls.rbegin(), calls.rend());
			for (size_t i = 0; i < calls.size() && i < 8; ++i) {
				std::fprintf(file, "  %.2f under %.120s\n", static_cast<double>(calls[i].first) / 1048576.0, calls[i].second.c_str());
			}
		}
	}

	// Before anything of the program's own is made.
	const bool gStarted = [] {
		char set[8] = {};
		if (!GetEnvironmentVariableA("SFE_ALLOCATION_TRACE", set, sizeof(set)) || set[0] != '1') {
			return false;
		}
		static constexpr const char* kFrom[3] = { "kernel32.dll", "kernelbase.dll", "ntdll.dll" };
		static constexpr const char* kNames[kWays][2] = { { "HeapAlloc", "RtlAllocateHeap" }, { "HeapReAlloc", "RtlReAllocateHeap" },
			{ "HeapFree", "RtlFreeHeap" }, { "VirtualAlloc", nullptr }, { "VirtualFree", nullptr } };
		for (int which = 0; which < kWays; ++which) {
			for (int from = 0; from < 3; ++from) {
				if (const char* name = kNames[which][from == 2 ? 1 : 0]) {
					gWays[which][from] = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleA(kFrom[from]), name));
				}
			}
		}
		// Called by the last of them, which stands under the others: those go through tables changed here too, and back to us.
		gAllocate = reinterpret_cast<AllocateFn>(gWays[0][2]);
		gAllocateAgain = reinterpret_cast<AllocateAgainFn>(gWays[1][2]);
		gFree = reinterpret_cast<FreeFn>(gWays[2][2]);
		gPages = reinterpret_cast<PagesFn>(gWays[3][1]);
		gFreePages = reinterpret_cast<FreePagesFn>(gWays[4][1]);
		for (int from = 0; from < 2; ++from) {
			gAddressOf[from] = reinterpret_cast<AddressOfFn>(GetProcAddress(GetModuleHandleA(kFrom[from]), "GetProcAddress"));
		}
		if (!gAllocate || !gAllocateAgain || !gFree || !gPages || !gFreePages) {
			return false;
		}
		// Made here, before anything is counted: made by the first to be counted, its own memory would come back for it.
		tInside = true;
		tables();
		tInside = false;
		gCounting = true;
		HMODULE modules[512];
		DWORD bytes = 0;
		if (K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes)) {
			for (size_t i = 0; i < (std::min)(bytes / sizeof(HMODULE), std::size(modules)); ++i) {
				takeOver(reinterpret_cast<uint8_t*>(modules[i]));
			}
		}
		using RegisterFn = LONG(NTAPI*)(ULONG, void(CALLBACK*)(ULONG, const Loaded*, void*), void*, void**);
		if (const auto watch = reinterpret_cast<RegisterFn>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "LdrRegisterDllNotification"))) {
			static void* cookie = nullptr;
			watch(0, onLoaded, nullptr, &cookie);
		}
		return true;
	}();
}

namespace SFE::AllocationTrace {
	std::string command(const Json::Value& args) {
		const auto path = args.isObject() ? args.get("path", "").asString() : std::string();
		const size_t most = args.isObject() ? args.get("most", 200).asUInt() : 200u;
		if (path.empty()) {
			return "which file? {\"path\": ...}";
		}
		if (!gCounting) {
			std::FILE* file = nullptr;
			if (fopen_s(&file, path.c_str(), "wb") != 0 || !file) {
				return "not written: " + path;
			}
			writeHeaps(file);
			std::fclose(file);
			return "the heaps alone (who asked is counted in a game started with SFE_ALLOCATION_TRACE=1 in its environment) written to " + path;
		}
		tInside = true;
		std::vector<Place, Raw<Place>> places;
		{
			auto& all = tables();
			std::lock_guard lock(all.mutex);
			for (const auto& [key, place] : all.places) {
				if (place.bytes > 0) {
					places.push_back(place);
				}
			}
		}
		std::sort(places.begin(), places.end(), [](const Place& a, const Place& b) { return a.bytes > b.bytes; });
		int64_t sum = 0;
		for (const auto& place : places) {
			sum += place.bytes;
		}
		std::FILE* file = nullptr;
		if (fopen_s(&file, path.c_str(), "wb") != 0 || !file) {
			tInside = false;
			return "not written: " + path;
		}
		const HANDLE process = GetCurrentProcess();
		SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
		SymInitialize(process, nullptr, TRUE); // already done by whoever asked first: then this does nothing
		std::fprintf(file, "%.1f MiB held in %zu places\n", static_cast<double>(sum) / 1048576.0, places.size());
		writeModules(file, process, places);
		for (size_t i = 0; i < places.size() && i < most; ++i) {
			const auto& place = places[i];
			std::fprintf(file, "\n%.2f MiB, %lld written down\n", static_cast<double>(place.bytes) / 1048576.0, static_cast<long long>(place.pieces));
			for (int k = 0; k < place.count; ++k) {
				alignas(SYMBOL_INFO) char room[sizeof(SYMBOL_INFO) + 512] = {};
				auto* symbol = reinterpret_cast<SYMBOL_INFO*>(room);
				symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
				symbol->MaxNameLen = 500;
				DWORD64 past = 0;
				DWORD column = 0;
				IMAGEHLP_LINE64 line{ sizeof(IMAGEHLP_LINE64) };
				// The call before the place it comes back to.
				const auto address = reinterpret_cast<DWORD64>(place.frames[k]) - 1;
				const bool named = SymFromAddr(process, address, &past, symbol);
				const bool lined = SymGetLineFromAddr64(process, address, &column, &line);
				const char* where = lined ? line.FileName : "";
				if (const char* source = std::strstr(where, "\\src\\")) {
					where = source + 5;
				}
				// Without a line the name is only the nearest its library tells of: the library itself is the surer.
				const auto module = lined ? std::string() : moduleOf(static_cast<const uint8_t*>(place.frames[k]) - 1);
				std::fprintf(file, "  %.180s  %s:%lu\n", named ? symbol->Name : "?", lined ? where : module.c_str(), lined ? line.LineNumber : 0ul);
			}
		}
		std::fprintf(file, "\n");
		writeHeaps(file);
		std::fclose(file);
		tInside = false;
		return "written to " + path;
	}
#else
namespace SFE::AllocationTrace {
	std::string command(const Json::Value&) {
		return "not told on this system";
	}
#endif

	std::string commandHelp() {
		return "Who holds the computer's memory: {\"path\": file} writes the process's heaps -- what of them is in use, what was given back "
			"and is still kept from the system, and in pieces of what size -- and, in a game started with SFE_ALLOCATION_TRACE=1 in its "
			"environment, the places that asked for what is held now, the driver's and the libraries' too, the most first, each with its "
			"calls (\"most\": how many, 200). The game stands for seconds.";
	}
}

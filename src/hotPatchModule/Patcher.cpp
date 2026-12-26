#include "hotPatchModule/Patcher.h"

#include "hotPatchModule/LinkerMap.h"
#include "hotPatchModule/ObjectFile.h"
#include "hotPatchModule/ProgramDatabase.h"
#include "logsModule/CrashReport.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#include <psapi.h>
#include <tlhelp32.h>
#pragma comment(lib, "dbghelp.lib")
#endif

namespace SFE::HotPatch {
	namespace {
		struct Symbol {
			uintptr_t address = 0;
			bool function = false;
			bool ambiguous = false; // two of one name in one object file: neither is taken
		};
		using Table = std::unordered_map<std::string_view, Symbol>;

		std::string lower(std::string text) {
			std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return text;
		}

		uintptr_t alignUp(uintptr_t value, uintptr_t alignment) {
			return (value + alignment - 1) & ~(alignment - 1);
		}

		bool startsWith(std::string_view text, std::string_view prefix) {
			return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
		}

		// A name a table keeps: not a section's, a label's ($LN5, $unwind$...) or the compiler's own (@feat.00).
		bool tabled(std::string_view name) {
			return !name.empty() && name[0] != '$' && name[0] != '.' && name[0] != '@';
		}

		std::string pathKey(const std::filesystem::path& path) {
			std::error_code ec;
			auto absolute = std::filesystem::absolute(path, ec);
			return lower((ec ? path : absolute).lexically_normal().string());
		}
	}

#ifdef _WIN32
	namespace {
		constexpr uint16_t kRelAbsolute = 0x0000, kRelAddr64 = 0x0001, kRelAddr32 = 0x0002, kRelAddr32Nb = 0x0003,
			kRelRel32 = 0x0004, kRelRel32_5 = 0x0009, kRelSecRel = 0x000B;
		constexpr uint8_t kClassExternal = 2, kClassStatic = 3, kClassWeakExternal = 105;
		constexpr uint8_t kComdatNoDuplicates = 1, kComdatAssociative = 5;

		bool kept(const ObjectFile::Section& s) {
			return !(s.characteristics & (IMAGE_SCN_LNK_INFO | IMAGE_SCN_LNK_REMOVE | IMAGE_SCN_MEM_DISCARDABLE))
				&& !startsWith(s.name, ".debug") && s.name != ".drectve";
		}

		bool isCode(const ObjectFile::Section& s) {
			return (s.characteristics & (IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE)) != 0;
		}

		bool isWritable(const ObjectFile::Section& s) {
			return (s.characteristics & (IMAGE_SCN_MEM_WRITE | IMAGE_SCN_CNT_UNINITIALIZED_DATA)) != 0;
		}

		uintptr_t alignmentOf(const ObjectFile::Section& s) {
			const uint32_t bits = (s.characteristics & IMAGE_SCN_ALIGN_MASK) >> 20;
			const uintptr_t alignment = bits ? uintptr_t(1) << (bits - 1) : 16;
			return isCode(s) ? std::max<uintptr_t>(alignment, 16) : alignment;
		}

		// A code section takes at least 16 bytes, so every function in new memory has room for a jump of its own when
		// a later patch replaces it.
		size_t spanOf(const ObjectFile::Section& s) {
			return isCode(s) ? alignUp(std::max<size_t>(s.size, 16), 16) : s.size;
		}

		std::string plainName(std::string_view decorated) {
			if (decorated.empty() || decorated[0] != '?') {
				return std::string(decorated);
			}
			char buffer[1024];
			const std::string name(decorated);
			if (UnDecorateSymbolName(name.c_str(), buffer, sizeof(buffer), UNDNAME_NAME_ONLY) == 0) {
				return name;
			}
			return buffer;
		}

		bool executable(uintptr_t address) {
			MEMORY_BASIC_INFORMATION info{};
			if (!VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) || info.State != MEM_COMMIT) {
				return false;
			}
			return (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
		}

		bool fitsInt32(int64_t value) {
			return value >= INT32_MIN && value <= INT32_MAX;
		}

		// The compiler's guards of a function's statics: `?$TSS<n>@<scope>` (a static made once, its threads waiting on
		// it) and `?$S<n>@<scope>` (the bits of a function's thread_locals made on each thread). It numbers them by its own
		// count over the function or the file, so a static added before another renumbers that one's guard (the lighting
		// pass's one static's $TSS3 came out $TSS4 when a static went in before it, which took $TSS1): a guard goes with
		// what it guards, never by its number.
		enum class Guard { None, Once, Bits };
		bool numbered(std::string_view name, std::string_view prefix) {
			if (!startsWith(name, prefix)) {
				return false;
			}
			size_t i = prefix.size();
			while (i < name.size() && std::isdigit(static_cast<unsigned char>(name[i]))) {
				++i;
			}
			return i > prefix.size() && i < name.size() && name[i] == '@';
		}
		Guard guardKind(std::string_view name) {
			return numbered(name, "?$TSS") ? Guard::Once : numbered(name, "?$S") ? Guard::Bits : Guard::None;
		}
		// A guard's name without its number: its scope, which its function's other guards of that scope share.
		std::string_view guardScope(std::string_view name) {
			const size_t at = name.find('@');
			return at == std::string_view::npos ? std::string_view{} : name.substr(at);
		}
		// A static of a function (`?calls@?1??hotPatchLocal@@YAHXZ@4V...`): not a guard, a string or the compiler's own.
		bool isLocalStatic(std::string_view name) {
			if (name.size() < 4 || name[0] != '?' || name[1] == '?' || name[1] == '$') {
				return false;
			}
			const size_t at = name.find("@?");
			if (at == std::string_view::npos) {
				return false;
			}
			size_t i = at + 2;
			while (i < name.size() && std::isdigit(static_cast<unsigned char>(name[i]))) {
				++i;
			}
			return i > at + 2 && name.substr(i, 2) == "??";
		}
		// What names a static of a function in its making: the static, or the destructor its making leaves to atexit
		// (`??__Fcalls@?1??hotPatchLocal@@YAHXZ@YAXXZ`: an object made empty, already the zeros its storage starts as, is
		// not written to in its making at all).
		bool namesLocalStatic(std::string_view name) {
			return isLocalStatic(name) || (startsWith(name, "??__F") && isLocalStatic(std::string("?") + std::string(name.substr(5))));
		}

		uintptr_t gProgramBase = 0;

		// The patches' functions, for a crash report's stack (LogsModule::CrashReport::nameCode): each patch's own list,
		// made with it, put up as it goes in and never changed or freed after, the newest first; read with no lock.
		struct NamedCode {
			uintptr_t begin = 0;
			uintptr_t end = 0;
			const char* name = nullptr;
		};
		struct NamedPatch {
			const NamedPatch* older = nullptr;
			std::vector<NamedCode> code; // by where it begins
			std::deque<std::string> names;
		};
		std::atomic<const NamedPatch*> gNamed{ nullptr };

		bool nameOf(uintptr_t address, const char** name, uintptr_t* start) {
			for (const NamedPatch* p = gNamed.load(std::memory_order_acquire); p; p = p->older) {
				const auto it = std::upper_bound(p->code.begin(), p->code.end(), address,
					[](uintptr_t a, const NamedCode& c) { return a < c.begin; });
				if (it != p->code.begin() && address < std::prev(it)->end) {
					*name = std::prev(it)->name;
					*start = std::prev(it)->begin;
					return true;
				}
			}
			return false;
		}

		// _CxxThrowException, for a patch's code: the same, but for the image base its throw information is read against.
		// The runtime asks which module holds the throw information, and no module holds a patch's memory; its offsets are
		// from the program's base, as the patch was linked.
		[[noreturn]] void __stdcall patchThrow(void* object, void* info) {
			constexpr DWORD kCppException = 0xE06D7363;  // 'msc' | 0xE0000000
			constexpr ULONG_PTR kMagic = 0x19930520;     // EH_MAGIC_NUMBER1
			constexpr ULONG_PTR kPureMagic = 0x01994000; // EH_PURE_MAGIC_NUMBER1
			constexpr uint32_t kPure = 0x8;              // TI_IsPure
			uint32_t attributes = 0;
			if (info) {
				std::memcpy(&attributes, info, 4);
			}
			void* imageBase = nullptr;
			if (info && !RtlPcToFileHeader(info, &imageBase)) {
				imageBase = reinterpret_cast<void*>(gProgramBase);
			}
			const ULONG_PTR parameters[4] = { (attributes & kPure) ? kPureMagic : kMagic, reinterpret_cast<ULONG_PTR>(object),
				reinterpret_cast<ULONG_PTR>(info), reinterpret_cast<ULONG_PTR>(imageBase) };
			RaiseException(kCppException, EXCEPTION_NONCONTINUABLE, 4, parameters);
			std::abort();
		}
	}

	struct Patch {
		uint8_t* memory = nullptr;
		size_t size = 0;
		RUNTIME_FUNCTION* table = nullptr;
		DWORD tableCount = 0;
		bool tableAdded = false;
		bool applied = false;

		struct Redirect {
			uintptr_t from = 0;
			uintptr_t to = 0;
			uint8_t form = 5; // 5: a jump at the function's start; 2: a short one there to a jump just before it
		};
		std::vector<Redirect> redirects;
		struct Define {
			int module = -1; // -1: an external
			std::string_view name;
			Symbol symbol;
		};
		std::vector<Define> defines;
		// Functions left as the program has them (their code came out the same): the patch's own copy is one more
		// place a later patch of them makes jump on.
		std::vector<std::pair<uintptr_t, uintptr_t>> copies;
		// Each function's start in new memory and the bytes it has there, for a later patch's jump.
		std::vector<std::pair<uintptr_t, uint32_t>> rooms;
		std::vector<uintptr_t> initialisers;
		// The names the defines key by, which the program's tables take over (a deque: none moves as more come).
		std::unique_ptr<std::deque<std::string>> names = std::make_unique<std::deque<std::string>>();
		std::unique_ptr<NamedPatch> named = std::make_unique<NamedPatch>(); // its functions, for a crash report
	};

	void PatchDeleter::operator()(Patch* patch) const {
		if (patch && !patch->applied) {
			if (patch->tableAdded) {
				RtlDeleteFunctionTable(patch->table);
			}
			if (patch->memory) {
				VirtualFree(patch->memory, 0, MEM_RELEASE);
			}
		}
		delete patch;
	}

	struct Patcher::State {
		uint8_t* base = nullptr;
		size_t imageSize = 0;
		struct Range {
			uintptr_t begin = 0;
			uintptr_t end = 0;
		};
		std::vector<Range> sections; // the program's, by its section numbers less one
		std::vector<Range> code;     // where a jump may be written: the program's code and the patches'
		std::vector<uintptr_t> starts; // the program's functions, sorted
		std::unordered_map<uintptr_t, uint32_t> patchRoom;
		LinkerMap map;
		Table globals;
		std::vector<Module> modules;
		std::vector<Table> statics;
		// Each module's anonymous namespace, by the name the program has it under (ObjectFile.h's anonymousIn); empty: the
		// program has no name in one of it. What the tables key by has it, and an object file rebuilt may come with another:
		// the name is worked out from the file's path, and a compiler's cache shared by several checkouts gives one what
		// another compiled.
		std::vector<std::string> anonymous;
		std::unordered_map<std::string, size_t> moduleByPath;
		// For a function's newest code: the places of its older ones, each to jump straight to the next.
		std::unordered_map<uintptr_t, std::vector<uintptr_t>> older;
		std::vector<std::unique_ptr<std::deque<std::string>>> names; // the applied patches', which the tables key by
		bool open = false;

		const Range* codeRangeOf(uintptr_t address) const {
			for (const Range& r : code) {
				if (address >= r.begin && address < r.end) {
					return &r;
				}
			}
			return nullptr;
		}

		// The bytes from a function's start that are its own: up to the next function, or its section's end.
		uint32_t roomAt(uintptr_t address) const {
			if (const auto it = patchRoom.find(address); it != patchRoom.end()) {
				return it->second;
			}
			const Range* range = codeRangeOf(address);
			if (!range) {
				return 0;
			}
			uintptr_t end = range->end;
			const auto next = std::upper_bound(starts.begin(), starts.end(), address);
			if (next != starts.end() && *next < end) {
				end = *next;
			}
			return static_cast<uint32_t>(std::min<uintptr_t>(end - address, 4096));
		}

		const Range* sectionOf(uintptr_t address) const {
			for (const Range& r : sections) {
				if (address >= r.begin && address < r.end) {
					return &r;
				}
			}
			return nullptr;
		}
	};

	Patcher::Patcher() : mState(std::make_unique<State>()) {}
	Patcher::~Patcher() = default;

	bool Patcher::isOpen() const {
		return mState->open;
	}

	const std::vector<Patcher::Module>& Patcher::modules() const {
		return mState->modules;
	}

	bool Patcher::open(std::string& error) {
		State& st = *mState;
		st = State{};
		st.base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
		gProgramBase = reinterpret_cast<uintptr_t>(st.base);
		LogsModule::CrashReport::nameCode(&nameOf);
		const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(st.base);
		const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(st.base + dos->e_lfanew);
		if (nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) {
			error = "only an x64 program is patched";
			return false;
		}
		st.imageSize = nt->OptionalHeader.SizeOfImage;
		const auto* section = IMAGE_FIRST_SECTION(nt);
		for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
			const uintptr_t begin = reinterpret_cast<uintptr_t>(st.base) + section->VirtualAddress;
			const uintptr_t end = begin + std::max<uintptr_t>(section->Misc.VirtualSize, section->SizeOfRawData);
			st.sections.push_back({ begin, end });
			if (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) {
				st.code.push_back({ begin, end });
			}
		}

		// The map beside the program, of this very link.
		wchar_t exe[MAX_PATH * 4];
		const DWORD exeLength = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
		std::filesystem::path mapPath = std::filesystem::path(std::wstring(exe, exeLength)).replace_extension(".map");
		if (!st.map.read(mapPath, error)) {
			return false;
		}
		// This link's: its stamp the program's, or -- an incremental link leaves the first one's stamp -- written with the
		// program and starting it where it starts.
		if (st.map.timestamp() != nt->FileHeader.TimeDateStamp) {
			std::error_code ec;
			const auto exeTime = std::filesystem::last_write_time(std::filesystem::path(std::wstring(exe, exeLength)), ec);
			const auto mapTime = std::filesystem::last_write_time(mapPath, ec);
			const auto apart = exeTime > mapTime ? exeTime - mapTime : mapTime - exeTime;
			const bool entry = st.map.entrySection() > 0 && st.map.entrySection() <= st.sections.size()
				&& st.sections[st.map.entrySection() - 1].begin + st.map.entryOffset()
					== reinterpret_cast<uintptr_t>(st.base) + nt->OptionalHeader.AddressOfEntryPoint;
			if (ec || apart > std::chrono::seconds(60) || !entry) {
				error = mapPath.string() + " is of another link than the running program";
				return false;
			}
		}

		// The debug database the program names, for the object files it was linked from.
		const auto& debug = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
		const auto* entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(st.base + debug.VirtualAddress);
		std::string pdbPath;
		std::array<uint8_t, 16> guid{};
		for (DWORD i = 0; i < debug.Size / sizeof(IMAGE_DEBUG_DIRECTORY); ++i) {
			if (entries[i].Type != IMAGE_DEBUG_TYPE_CODEVIEW) {
				continue;
			}
			const uint8_t* data = st.base + entries[i].AddressOfRawData;
			if (std::memcmp(data, "RSDS", 4) == 0) {
				std::memcpy(guid.data(), data + 4, 16);
				pdbPath = reinterpret_cast<const char*>(data + 24);
				break;
			}
		}
		if (pdbPath.empty()) {
			error = "the program names no debug database";
			return false;
		}
		ProgramDatabase pdb;
		if (!pdb.open(pdbPath, error)) {
			return false;
		}
		if (pdb.guid() != guid) {
			error = pdbPath + " is of another link than the running program";
			return false;
		}
		std::unordered_map<std::string, size_t> moduleByKey;
		std::unordered_set<std::string> twice;
		for (const auto& m : pdb.modules()) {
			std::error_code ec;
			if (lower(m.object.extension().string()) != ".obj") {
				continue;
			}
			// A library keeps its objects' paths as its librarian was given them, from the folder it ran in: one the
			// library lies in or above.
			std::filesystem::path object = m.object;
			if (object.is_relative()) {
				object.clear();
				for (auto dir = m.library.parent_path(); !dir.empty(); dir = dir.parent_path()) {
					if (std::filesystem::is_regular_file(dir / m.object, ec)) {
						object = dir / m.object;
						break;
					}
					if (dir == dir.root_path()) {
						break;
					}
				}
			}
			if (object.empty() || !std::filesystem::is_regular_file(object, ec)) {
				continue;
			}
			Module module;
			module.object = object;
			module.library = m.library;
			module.key = (m.library.empty() ? std::string() : m.library.stem().string() + ":") + m.object.filename().string();
			const std::string key = lower(module.key);
			if (!moduleByKey.emplace(key, st.modules.size()).second) {
				twice.insert(key);
			}
			st.moduleByPath.emplace(pathKey(object), st.modules.size());
			st.modules.push_back(std::move(module));
		}
		st.statics.resize(st.modules.size());
		st.anonymous.resize(st.modules.size());

		// Every symbol where it is in this process.
		std::string objectKey;
		for (const LinkerMap::Entry& e : st.map.entries()) {
			if (e.section == 0 || e.section > st.sections.size()) {
				continue;
			}
			const State::Range& range = st.sections[e.section - 1];
			const uintptr_t address = range.begin + e.offset;
			if (address >= range.end) {
				continue;
			}
			if (e.function) {
				st.starts.push_back(address);
			}
			if (!e.isStatic) {
				st.globals.emplace(e.name, Symbol{ address, e.function });
			}
			const std::string_view anonymous = anonymousIn(e.name);
			if (e.isStatic ? !tabled(e.name) : anonymous.empty()) {
				continue;
			}
			objectKey.assign(e.object.data(), e.object.size());
			objectKey = lower(objectKey);
			const auto module = moduleByKey.find(objectKey);
			if (module == moduleByKey.end()) {
				continue;
			}
			if (twice.count(objectKey)) {
				continue;
			}
			if (std::string& name = st.anonymous[module->second]; name.empty()) {
				name = anonymous;
			}
			if (!e.isStatic) {
				continue;
			}
			auto [it, added] = st.statics[module->second].emplace(e.name, Symbol{ address, e.function });
			if (!added) {
				it->second.ambiguous = true;
			}
		}
		st.globals.emplace("__ImageBase", Symbol{ reinterpret_cast<uintptr_t>(st.base), false });
		st.map.dropEntries();

		// Functions the map may not have named still begin where the unwind data says: where a range of it begins that
		// is not chained to another (UNW_FLAG_CHAININFO, or its unwind data a range of another: a part of a function the
		// compiler split, which goes on from its first).
		const auto& exceptions = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
		const auto* functions = reinterpret_cast<const RUNTIME_FUNCTION*>(st.base + exceptions.VirtualAddress);
		for (DWORD i = 0; i < exceptions.Size / sizeof(RUNTIME_FUNCTION); ++i) {
			constexpr uint8_t kChainInfo = 0x4;
			const DWORD unwind = functions[i].UnwindData;
			if ((unwind & 1) || ((st.base[unwind] >> 3) & kChainInfo)) {
				continue;
			}
			st.starts.push_back(reinterpret_cast<uintptr_t>(st.base) + functions[i].BeginAddress);
		}
		std::sort(st.starts.begin(), st.starts.end());
		st.starts.erase(std::unique(st.starts.begin(), st.starts.end()), st.starts.end());
		st.open = true;
		return true;
	}

	namespace {
		// New memory for a patch where every reference between it and the program reaches: above the program, within the
		// 2 GB a 32-bit offset from the program's base spans.
		uint8_t* allocateNear(uint8_t* base, size_t imageSize, size_t size) {
			SYSTEM_INFO info{};
			GetSystemInfo(&info);
			const uintptr_t granularity = info.dwAllocationGranularity;
			const uintptr_t limit = reinterpret_cast<uintptr_t>(base) + 0x7FFF0000ull;
			uintptr_t address = alignUp(reinterpret_cast<uintptr_t>(base) + imageSize, granularity);
			while (address + size < limit) {
				MEMORY_BASIC_INFORMATION region{};
				if (!VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region))) {
					break;
				}
				const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
				if (region.State == MEM_FREE) {
					const uintptr_t start = alignUp((std::max)(address, reinterpret_cast<uintptr_t>(region.BaseAddress)), granularity);
					if (start + size <= regionEnd && start + size <= limit) {
						if (void* memory = VirtualAlloc(reinterpret_cast<void*>(start), size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE)) {
							return static_cast<uint8_t*>(memory);
						}
					}
				}
				address = alignUp(regionEnd, granularity);
			}
			return nullptr;
		}

		uintptr_t exportOf(std::string_view name) {
			HMODULE modules[1024];
			DWORD needed = 0;
			if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed)) {
				return 0;
			}
			const std::string text(name);
			for (DWORD i = 0; i < std::min<DWORD>(needed / sizeof(HMODULE), 1024); ++i) {
				if (const auto address = GetProcAddress(modules[i], text.c_str())) {
					return reinterpret_cast<uintptr_t>(address);
				}
			}
			return 0;
		}
	}

	PatchPtr Patcher::prepare(const std::vector<Rebuilt>& rebuilt, Report& report) {
		const auto started = std::chrono::steady_clock::now();
		State& st = *mState;
		PatchPtr patch(new Patch);
		if (!st.open) {
			report.error("the program's map and debug database are not read");
			return {};
		}
		const size_t n = rebuilt.size();
		std::vector<std::filesystem::path> objects(n);
		std::vector<ObjectFile> files(n);
		std::vector<int> moduleOf(n, -1);
		for (size_t f = 0; f < n; ++f) {
			objects[f] = rebuilt[f].object;
			std::string error;
			if (!files[f].read(objects[f], error)) {
				report.error(error);
				continue;
			}
			if (files[f].machine != IMAGE_FILE_MACHINE_AMD64) {
				report.error(objects[f].filename().string() + " is not compiled for x64");
			}
			if (rebuilt[f].module >= 0 && static_cast<size_t>(rebuilt[f].module) < st.modules.size()) {
				moduleOf[f] = rebuilt[f].module;
			}
			else if (const auto it = st.moduleByPath.find(pathKey(objects[f])); it != st.moduleByPath.end()) {
				moduleOf[f] = static_cast<int>(it->second);
			}
			else {
				report.error(objects[f].string() + " is not one of the program's object files (a new source file needs a restart)");
				continue;
			}
			// Its anonymous namespace by the program's name of it, wherever it was compiled: by that name are the statics in it
			// the program's. The program having none, its first patch's is the name for those after.
			std::string& anonymous = st.anonymous[moduleOf[f]];
			if (anonymous.empty()) {
				anonymous = files[f].anonymous;
			}
			else {
				files[f].renameAnonymous(anonymous);
			}
		}
		if (!report.ok) {
			return {};
		}

		// Where each section goes, then the thunks, the import slots and the unwind table after them.
		std::vector<std::vector<size_t>> offsets(n);
		size_t total = 0, unwindEntries = 0, undefinedCount = 0, importCount = 0;
		constexpr size_t kNotKept = SIZE_MAX;
		for (size_t f = 0; f < n; ++f) {
			const auto& sections = files[f].sections;
			offsets[f].assign(sections.size(), kNotKept);
			for (size_t s = 0; s < sections.size(); ++s) {
				if (!kept(sections[s])) {
					continue;
				}
				total = alignUp(total, alignmentOf(sections[s]));
				offsets[f][s] = total;
				total += spanOf(sections[s]);
				if (sections[s].name == ".pdata") {
					unwindEntries += sections[s].size / sizeof(RUNTIME_FUNCTION);
				}
			}
			for (const auto& sym : files[f].symbols) {
				if (!sym.aux && sym.section == 0 && (sym.storageClass == kClassExternal || sym.storageClass == kClassWeakExternal)) {
					++undefinedCount;
					importCount += startsWith(sym.name, "__imp_") ? 1 : 0;
				}
			}
		}
		const size_t thunkArea = alignUp(total, 16);
		const size_t thunkCapacity = undefinedCount + 64;
		const size_t slotArea = alignUp(thunkArea + thunkCapacity * 16, 8);
		const size_t tableArea = alignUp(slotArea + (importCount + 8) * 8, 8);
		const size_t size = alignUp(tableArea + unwindEntries * sizeof(RUNTIME_FUNCTION) + 16, 4096);
		patch->memory = allocateNear(st.base, st.imageSize, size);
		patch->size = size;
		if (!patch->memory) {
			report.error("no free memory within 2 GB of the program for " + std::to_string(size / 1024) + " KB of new code");
			return {};
		}
		const uintptr_t memory = reinterpret_cast<uintptr_t>(patch->memory);
		std::vector<std::vector<uintptr_t>> placed(n);
		for (size_t f = 0; f < n; ++f) {
			const auto& sections = files[f].sections;
			placed[f].assign(sections.size(), 0);
			for (size_t s = 0; s < sections.size(); ++s) {
				if (offsets[f][s] == kNotKept) {
					continue;
				}
				uint8_t* at = patch->memory + offsets[f][s];
				placed[f][s] = reinterpret_cast<uintptr_t>(at);
				if (isCode(sections[s])) {
					std::memset(at, 0xCC, spanOf(sections[s]));
				}
				if (const uint8_t* data = files[f].data(sections[s])) {
					std::memcpy(at, data, sections[s].size);
				}
			}
		}

		// Each object file's functions in their sections, sorted: where one ends, and the room it has; and which symbol
		// each is.
		std::vector<std::unordered_map<size_t, std::vector<uint32_t>>> functionStarts(n);
		std::vector<std::unordered_map<size_t, std::vector<std::pair<uint32_t, uint32_t>>>> functionSymbols(n);
		// And each writable section's named symbols, for a reference through the section's own symbol; and where each
		// read-only data symbol starts, for where one ends.
		std::vector<std::unordered_map<size_t, std::vector<std::pair<uint32_t, uint32_t>>>> writableSymbols(n);
		std::vector<std::unordered_map<size_t, std::vector<uint32_t>>> dataStarts(n);
		for (size_t f = 0; f < n; ++f) {
			const auto& file = files[f];
			for (uint32_t i = 0; i < file.symbols.size(); ++i) {
				const auto& sym = file.symbols[i];
				if (sym.aux || sym.section <= 0 || sym.sectionSymbol || offsets[f][sym.section - 1] == kNotKept) {
					continue;
				}
				const auto& section = file.sections[sym.section - 1];
				if (isCode(section) && sym.isFunction() && tabled(sym.name)) {
					functionStarts[f][sym.section - 1].push_back(sym.value);
					functionSymbols[f][sym.section - 1].emplace_back(sym.value, i);
				}
				if (isWritable(section) && !sym.name.empty()) {
					writableSymbols[f][sym.section - 1].emplace_back(sym.value, i);
				}
				else if (!isCode(section) && !startsWith(section.name, ".tls")) {
					dataStarts[f][sym.section - 1].push_back(sym.value);
				}
			}
			for (auto& [s, list] : functionStarts[f]) {
				std::sort(list.begin(), list.end());
			}
			for (auto& [s, list] : functionSymbols[f]) {
				std::sort(list.begin(), list.end());
			}
			for (auto& [s, list] : dataStarts[f]) {
				std::sort(list.begin(), list.end());
			}
			for (auto& [s, list] : writableSymbols[f]) {
				std::sort(list.begin(), list.end());
			}
		}
		const auto functionEnd = [&](size_t f, size_t s, uint32_t value, bool padded) -> uint32_t {
			const auto& list = functionStarts[f][s];
			const auto next = std::upper_bound(list.begin(), list.end(), value);
			if (next != list.end()) {
				return *next;
			}
			return static_cast<uint32_t>(padded ? spanOf(files[f].sections[s]) : files[f].sections[s].size);
		};

		// Each guard of statics made once (Guard::Once), with the static it guards: the last of the function's statics its
		// code refers to after the guard's _Init_thread_header call and before its footer (what is made; others of the
		// function its making reads come before it), or that static's destructor given to atexit; and every place such a
		// call is, for the functions they are in -- a static of an inline or template function is made wherever it was
		// inlined.
		struct Guarded {
			int64_t object = -1; // the static's symbol, or its destructor's
			std::vector<std::pair<size_t, uint32_t>> sites; // each header call: its section, its offset there
		};
		std::vector<std::unordered_map<uint32_t, Guarded>> guarded(n);
		for (size_t f = 0; f < n; ++f) {
			const auto& file = files[f];
			for (size_t s = 0; s < file.sections.size(); ++s) {
				if (!isCode(file.sections[s]) || offsets[f][s] == kNotKept) {
					continue;
				}
				auto relocations = file.sections[s].relocations;
				std::sort(relocations.begin(), relocations.end(), [](const auto& a, const auto& b) { return a.offset < b.offset; });
				int64_t last = -1, open = -1;
				for (const auto& r : relocations) {
					if (r.symbol >= file.symbols.size()) {
						continue;
					}
					const std::string_view name = file.symbols[r.symbol].name;
					if (guardKind(name) == Guard::Once) {
						last = r.symbol;
					}
					else if (name == "_Init_thread_header") {
						open = last;
						if (open >= 0) {
							guarded[f][static_cast<uint32_t>(open)].sites.emplace_back(s, r.offset);
						}
					}
					else if (name == "_Init_thread_footer" || name == "_Init_thread_abort") {
						open = -1;
					}
					else if (open >= 0 && namesLocalStatic(name)) {
						guarded[f][static_cast<uint32_t>(open)].object = r.symbol;
					}
				}
			}
		}
		const auto tableAddress = [&](const Table& table, std::string_view name) -> uintptr_t {
			const auto it = table.find(name);
			return it != table.end() && !it->second.ambiguous ? it->second.address : 0;
		};
		// A function of the program by its name, as the patch's object file `f` names it: an external, or one of the
		// object file's own.
		const auto programFunctionNamed = [&](size_t f, std::string_view name) -> uintptr_t {
			for (const Table* table : { &st.globals, &st.statics[moduleOf[f]] }) {
				const auto it = table->find(name);
				if (it != table->end() && it->second.function && !it->second.ambiguous && it->second.address) {
					return it->second.address;
				}
			}
			return 0;
		};
		// The program's function a patch's code at `at` of section `s` is in: the one of the name of the function there.
		const auto programFunction = [&](size_t f, size_t s, uint32_t at) -> uintptr_t {
			const auto list = functionSymbols[f].find(s);
			if (list == functionSymbols[f].end()) {
				return 0;
			}
			auto it = std::upper_bound(list->second.begin(), list->second.end(), std::make_pair(at, UINT32_MAX));
			if (it == list->second.begin()) {
				return 0;
			}
			// The first symbol of the last start at or before `at`.
			it = std::lower_bound(list->second.begin(), it, std::make_pair(std::prev(it)->first, 0u));
			const auto& sym = files[f].symbols[it->second];
			return tableAddress(sym.storageClass == kClassExternal ? st.globals : st.statics[moduleOf[f]], sym.name);
		};
		// The program's function a static of a function is of, by the static's name, which has the function's in it:
		// `?calls@?1??hotPatchLocal@@YAHXZ@4V...` is hotPatchLocal's (`?hotPatchLocal@@YAHXZ`), the static's type after
		// it; which '@' ends the function's name the tables say. A static's destructor (`??__Fcalls@?1??...`) names it too.
		// 0: none, or the program has it inlined everywhere.
		const auto ownerOf = [&](size_t f, std::string_view object) -> uintptr_t {
			const std::string name = startsWith(object, "??__F") ? "?" + std::string(object.substr(5)) : std::string(object);
			if (!isLocalStatic(name)) {
				return 0;
			}
			size_t begin = name.find("@?") + 2;
			while (begin < name.size() && std::isdigit(static_cast<unsigned char>(name[begin]))) {
				++begin;
			}
			++begin; // the '?' that ends the scope's number; the function's name starts at the next
			for (size_t end = name.find('@', begin + 1); end != std::string::npos; end = name.find('@', end + 1)) {
				if (const uintptr_t function = programFunctionNamed(f, std::string_view(name).substr(begin, end - begin))) {
					return function;
				}
			}
			return 0;
		};
		// Where a function of the program runs now: its newest patch's code, else its own.
		const auto newest = [&](uintptr_t function) {
			for (const auto& [to, froms] : st.older) {
				if (std::find(froms.begin(), froms.end(), function) != froms.end()) {
					return to;
				}
			}
			return function;
		};
		// The makings of statics made once in the code a function runs now: each guard, and where its making is, from its
		// _Init_thread_header call (told the guard by a lea rcx before it) to its footer.
		const uintptr_t header = tableAddress(st.globals, "_Init_thread_header");
		const uintptr_t footer = tableAddress(st.globals, "_Init_thread_footer");
		struct Making {
			uintptr_t guard = 0;
			uintptr_t from = 0, to = 0;
		};
		const auto makings = [&](uintptr_t function) {
			std::vector<Making> found;
			// The whole function, up to the next one: its unwind data's first range may be only a part of it, the rest
			// chained after it (the test subject's vector is made in such a part).
			const State::Range* range = header && footer ? st.codeRangeOf(function) : nullptr;
			if (!range) {
				return found;
			}
			uintptr_t stop = range->end;
			if (const auto room = st.patchRoom.find(function); room != st.patchRoom.end()) {
				stop = function + room->second;
			}
			else if (const auto next = std::upper_bound(st.starts.begin(), st.starts.end(), function); next != st.starts.end() && *next < stop) {
				stop = *next;
			}
			const uintptr_t begin = function;
			const size_t size = stop - begin;
			const auto* code = reinterpret_cast<const uint8_t*>(begin);
			// Where a call at `i` goes, through a patch's thunk (jmp [slot]) or a jump.
			const auto callee = [&](size_t i) -> uintptr_t {
				int32_t rel;
				std::memcpy(&rel, code + i + 1, 4);
				uintptr_t to = begin + i + 5 + static_cast<intptr_t>(rel);
				if (to != header && to != footer && st.codeRangeOf(to) && st.codeRangeOf(to + 6)) {
					const auto* at = reinterpret_cast<const uint8_t*>(to);
					if (at[0] == 0xE9) {
						std::memcpy(&rel, at + 1, 4);
						to = to + 5 + static_cast<intptr_t>(rel);
					}
					else if (at[0] == 0xFF && at[1] == 0x25) {
						std::memcpy(&rel, at + 2, 4);
						std::memcpy(&to, reinterpret_cast<const void*>(to + 6 + static_cast<intptr_t>(rel)), 8);
					}
				}
				return to;
			};
			for (size_t i = 0; i + 5 <= size; ++i) {
				if (code[i] != 0xE8) {
					continue;
				}
				const uintptr_t to = callee(i);
				if (to == header) {
					found.push_back({ 0, begin + i + 5, begin + size });
					for (size_t back = 7; back <= 24 && back <= i; ++back) {
						const uint8_t* lea = code + i - back;
						if (lea[0] == 0x48 && lea[1] == 0x8D && lea[2] == 0x0D) {
							int32_t d;
							std::memcpy(&d, lea + 3, 4);
							found.back().guard = begin + (i - back) + 7 + static_cast<intptr_t>(d);
							break;
						}
					}
					if (!found.back().guard) {
						found.pop_back();
					}
				}
				else if (to == footer && !found.empty() && found.back().to == begin + size) {
					found.back().to = begin + i;
				}
			}
			return found;
		};
		// Whether a making refers to `object`: a RIP-relative operand in it, its instruction ending 0, 1, 2 or 4 bytes after.
		const auto refersTo = [](const Making& making, uintptr_t object) {
			for (uintptr_t at = making.from; at + 4 <= making.to; ++at) {
				int32_t d;
				std::memcpy(&d, reinterpret_cast<const void*>(at), 4);
				for (const uintptr_t after : { 0, 1, 2, 4 }) {
					if (at + 4 + after + static_cast<intptr_t>(d) == object) {
						return true;
					}
				}
			}
			return false;
		};
		// Each guard of the patch's statics made once, as the program has it. A static the program has is made by the
		// program's guard of it, never one of the patch's own: a guard of its own would find it not made and make it
		// again, over the value the program's code goes on reading (a type's number from a counter, given out anew, and
		// what the program keeps by the old number is lost to the patch and to the program alike). That guard is found
		// where the program makes the static: in the static's own function, when the program has it on its own, else in
		// the program's of each function the patch makes it in (one object file inlines a template function where
		// another calls it, so the program's function of a name the patch makes it in may only call the one that makes
		// it). Not found there, an inline or template function's guard (external: every object file of the program
		// has that one, by its name) is the program's of its name; a guard of one object file's own is numbered by the
		// compiler's count over the file, so its name may be another static's, and a static the program makes with no
		// guard (a constant there from its start) has none to take: the patch is refused, aloud.
		// A new static: a guard of its own (0). A guard whose making refers to no static (one no code reads, made for
		// what its making does, whose storage the compiler left out): an external one by its name; one of the object
		// file's own takes the one guard of the program's function left over, one to one, else its own.
		// Guards not in here (their making nowhere in the patch's code) go by their names.
		std::vector<std::unordered_map<uint32_t, uintptr_t>> guardFrom(n);
		std::unordered_map<uintptr_t, std::vector<Making>> madeIn;
		const auto makingsIn = [&](uintptr_t function) -> const std::vector<Making>& {
			auto [it, fresh] = madeIn.try_emplace(function);
			if (fresh) {
				it->second = makings(newest(function));
			}
			return it->second;
		};
		std::unordered_set<uintptr_t> claimed; // the program's guards taken
		for (size_t f = 0; f < n; ++f) {
			const auto& file = files[f];
			std::vector<uint32_t> guards;
			for (const auto& [i, g] : guarded[f]) {
				guards.push_back(i);
			}
			std::sort(guards.begin(), guards.end());
			std::unordered_map<uintptr_t, std::vector<uint32_t>> unpaired; // by the program's function of their first making
			for (const uint32_t i : guards) {
				const Guarded& g = guarded[f].at(i);
				const bool external = file.symbols[i].storageClass == kClassExternal;
				if (g.object < 0) {
					if (!external) {
						if (const uintptr_t function = programFunction(f, g.sites.front().first, g.sites.front().second)) {
							unpaired[function].push_back(i);
						}
					}
					continue;
				}
				const auto& object = file.symbols[g.object];
				const uintptr_t kept = tableAddress(object.storageClass == kClassExternal ? st.globals : st.statics[moduleOf[f]], object.name);
				if (!kept) {
					guardFrom[f][i] = 0;
					continue;
				}
				// A destructor is called by a patch's code where that patch has it: its new code, or its own copy of code
				// that came out the same; every such place of it, the program's own among them.
				std::vector<uintptr_t> places{ kept };
				const uintptr_t now = newest(kept);
				places.push_back(now);
				if (const auto older = st.older.find(now); older != st.older.end()) {
					places.insert(places.end(), older->second.begin(), older->second.end());
				}
				std::vector<uintptr_t> where;
				const auto look = [&](uintptr_t function) {
					if (function && std::find(where.begin(), where.end(), function) == where.end()) {
						where.push_back(function);
					}
				};
				look(ownerOf(f, object.name));
				for (const auto& [s, at] : g.sites) {
					look(programFunction(f, s, at));
				}
				uintptr_t from = 0;
				for (size_t w = 0; w < where.size() && !from; ++w) {
					for (const Making& making : makingsIn(where[w])) {
						if (!claimed.count(making.guard)
							&& std::any_of(places.begin(), places.end(), [&](uintptr_t at) { return refersTo(making, at); })) {
							from = making.guard;
							break;
						}
					}
				}
				if (from) {
					claimed.insert(from);
					guardFrom[f][i] = from;
				}
				else if (!external || !tableAddress(st.globals, file.symbols[i].name)) {
					report.error(plainName(object.name) + ": no guard of the program's found where it makes it (or it makes it "
						"with none), and one of the patch's own would make it again over what the program holds (restart for it)");
				}
			}
			for (const auto& [function, list] : unpaired) {
				std::vector<uintptr_t> left;
				for (const Making& making : makingsIn(function)) {
					if (!claimed.count(making.guard)) {
						left.push_back(making.guard);
					}
				}
				for (const uint32_t i : list) {
					guardFrom[f][i] = list.size() == 1 && left.size() == 1 ? left[0] : 0;
				}
			}
		}
		// A guard of the patch: the program's, as above; the bits of a function's thread_locals (Guard::Bits), that
		// function's in the program (a thread_local the program does not have is not patched at all, so they are the same
		// thread_locals), never another's of its number: none there, they are new. `byName`: the program's guard of its
		// name, taken only where what a guard made once guards is not known.
		const auto programGuardOf = [&](size_t f, uint32_t i, uintptr_t byName) -> uintptr_t {
			const auto& sym = files[f].symbols[i];
			if (guardKind(sym.name) == Guard::Bits) {
				const Table& table = sym.storageClass == kClassExternal ? st.globals : st.statics[moduleOf[f]];
				uintptr_t found = 0;
				for (const auto& [other, symbol] : table) {
					if (symbol.address && !symbol.ambiguous && guardKind(other) == Guard::Bits && guardScope(other) == guardScope(sym.name)) {
						if (found && found != symbol.address) {
							return 0;
						}
						found = symbol.address;
					}
				}
				return found;
			}
			const auto it = guardFrom[f].find(i);
			return it != guardFrom[f].end() ? it->second : byName;
		};

		// Definitions: each symbol's address. A function is new code, the program's one of its name made to jump to
		// it; a writable static the program has is the program's (a guard of statics the program's guard of what it
		// guards); anything else is the patch's own.
		std::vector<std::vector<uintptr_t>> address(n);
		std::vector<std::vector<uint8_t>> known(n), fromProgram(n), dropped(n);
		std::unordered_map<std::string_view, uintptr_t> batch;
		std::unordered_set<uintptr_t> redirected;
		// The patch's functions, settled once every name is: replaced, or left as they are.
		struct Function {
			size_t f, s;
			uint32_t symbol;
			uintptr_t here;
			uintptr_t old; // the program's of its name; 0: none, the function is new
			int module;    // -1: an external
		};
		std::vector<Function> functions;
		const auto keepName = [&](std::string_view name) -> std::string_view {
			return patch->names->emplace_back(name);
		};
		const auto redirect = [&](uintptr_t from, uintptr_t to, std::string_view name) {
			if (!redirected.insert(from).second) {
				return;
			}
			if (!st.codeRangeOf(from)) {
				report.warnings.push_back(plainName(name) + ": not in the program's code, left as it was");
				return;
			}
			const uint32_t room = st.roomAt(from);
			if (room >= 5) {
				patch->redirects.push_back({ from, to, 5 });
				return;
			}
			const auto* before = reinterpret_cast<const uint8_t*>(from) - 5;
			const State::Range* range = st.codeRangeOf(from);
			const bool padding = room >= 2 && from - 5 >= range->begin
				&& std::all_of(before, before + 5, [](uint8_t b) { return b == 0xCC || b == 0x90; });
			if (padding) {
				patch->redirects.push_back({ from, to, 2 });
				return;
			}
			report.warnings.push_back(plainName(name) + ": " + std::to_string(room) + " bytes, too small for a jump; the old code stays");
		};

		for (size_t f = 0; f < n; ++f) {
			const auto& file = files[f];
			const int module = moduleOf[f];
			address[f].assign(file.symbols.size(), 0);
			known[f].assign(file.symbols.size(), 0);
			fromProgram[f].assign(file.symbols.size(), 0);
			dropped[f].assign(file.sections.size(), 0);
			for (uint32_t i = 0; i < file.symbols.size(); ++i) {
				const auto& sym = file.symbols[i];
				if (sym.aux) {
					continue;
				}
				if (sym.section == -1) {
					address[f][i] = sym.value;
					known[f][i] = 1;
					continue;
				}
				if (sym.section <= 0) {
					continue; // undefined: resolved below
				}
				const size_t s = sym.section - 1;
				if (s >= file.sections.size() || offsets[f][s] == kNotKept) {
					continue;
				}
				const auto& section = file.sections[s];
				const uintptr_t here = placed[f][s] + sym.value;
				address[f][i] = here;
				known[f][i] = 1;
				const bool external = sym.storageClass == kClassExternal;
				if (sym.sectionSymbol || !tabled(sym.name) || (!external && sym.storageClass != kClassStatic)) {
					continue;
				}
				if (external) {
					if (const auto it = batch.find(sym.name); it != batch.end()) {
						// A COMDAT another object file of the patch has too: that one's is taken, this one's section and
						// those going with it (its initialiser among them) dropped, as the linker would.
						address[f][i] = it->second;
						if (section.comdatSelection != 0) {
							dropped[f][s] = 1;
						}
						continue;
					}
				}
				const Table& table = external ? st.globals : st.statics[module];
				const auto old = table.find(sym.name);
				const bool hasOld = old != table.end() && !old->second.ambiguous && old->second.address != 0;
				if (old != table.end() && old->second.ambiguous) {
					report.warnings.push_back(plainName(sym.name) + ": two of that name in " + st.modules[module].key + ", taken as new");
				}
				if (isCode(section) && sym.isFunction()) {
					const uint32_t end = functionEnd(f, s, sym.value, true);
					patch->rooms.emplace_back(here, end - sym.value);
					patch->named->code.push_back({ here, here + (end - sym.value), patch->named->names.emplace_back(plainName(sym.name)).c_str() });
					functions.push_back({ f, s, i, here, hasOld ? old->second.address : 0, external ? -1 : module });
				}
				else if (isWritable(section) || startsWith(section.name, ".tls")) {
					const uintptr_t from = guardKind(sym.name) != Guard::None ? programGuardOf(f, i, hasOld ? old->second.address : 0)
						: hasOld ? old->second.address : 0;
					if (from) {
						address[f][i] = from;
						fromProgram[f][i] = 1;
						++report.kept;
					}
					else if (startsWith(section.name, ".tls")) {
						report.error(plainName(sym.name) + ": a thread_local the program does not have (restart for it)");
					}
					else {
						++report.added;
						patch->defines.push_back({ external ? -1 : module, keepName(sym.name), Symbol{ here, false } });
					}
				}
				if (external) {
					batch.emplace(sym.name, address[f][i]);
				}
			}
		}

		for (size_t f = 0; f < n; ++f) {
			const auto& sections = files[f].sections;
			for (size_t s = 0; s < sections.size(); ++s) {
				const uint32_t with = sections[s].associated;
				if (sections[s].comdatSelection == kComdatAssociative && with > 0 && with <= sections.size() && dropped[f][with - 1]) {
					dropped[f][s] = 1;
				}
			}
		}

		// The rest of the names: in the patch, the program, through an /alternatename, a weak external's default, or a
		// library loaded in the process (an import the program did not have gets a slot of its own).
		size_t thunks = 0, slots = 0;
		std::unordered_map<std::string, uintptr_t> imported;
		std::vector<std::string> missing;
		const auto resolve = [&](auto& self, size_t f, std::string_view name, int depth) -> uintptr_t {
			// A throw from the patch's code goes through patchThrow.
			if (name == "_CxxThrowException") {
				return reinterpret_cast<uintptr_t>(&patchThrow);
			}
			if (name == "__imp__CxxThrowException") {
				if (const auto it = imported.find(std::string(name)); it != imported.end()) {
					return it->second;
				}
				auto* slot = reinterpret_cast<uintptr_t*>(patch->memory + slotArea) + slots++;
				*slot = reinterpret_cast<uintptr_t>(&patchThrow);
				imported.emplace(std::string(name), reinterpret_cast<uintptr_t>(slot));
				return reinterpret_cast<uintptr_t>(slot);
			}
			if (const auto it = batch.find(name); it != batch.end()) {
				return it->second;
			}
			if (const auto it = st.globals.find(name); it != st.globals.end() && it->second.address) {
				return it->second.address;
			}
			if (depth < 4) {
				for (const auto& [from, to] : files[f].alternateNames) {
					if (from == name) {
						if (const uintptr_t found = self(self, f, to, depth + 1)) {
							return found;
						}
					}
				}
			}
			const std::string text(name);
			if (const auto it = imported.find(text); it != imported.end()) {
				return it->second;
			}
			uintptr_t found = 0;
			if (startsWith(name, "__imp_")) {
				if (const uintptr_t target = exportOf(name.substr(6)); target && slots < importCount + 8) {
					auto* slot = reinterpret_cast<uintptr_t*>(patch->memory + slotArea) + slots++;
					*slot = target;
					found = reinterpret_cast<uintptr_t>(slot);
				}
			}
			else {
				found = exportOf(name);
			}
			if (found) {
				imported.emplace(text, found);
			}
			return found;
		};
		for (size_t f = 0; f < n; ++f) {
			const auto& file = files[f];
			for (uint32_t i = 0; i < file.symbols.size(); ++i) {
				const auto& sym = file.symbols[i];
				if (sym.aux || sym.section != 0 || known[f][i]) {
					continue;
				}
				if (sym.storageClass != kClassExternal && sym.storageClass != kClassWeakExternal) {
					continue;
				}
				uintptr_t found = resolve(resolve, f, sym.name, 0);
				if (!found && sym.storageClass == kClassWeakExternal && sym.weakDefault < file.symbols.size()) {
					const uint32_t fallback = sym.weakDefault;
					found = known[f][fallback] ? address[f][fallback] : resolve(resolve, f, file.symbols[fallback].name, 0);
				}
				if (found) {
					address[f][i] = found;
					known[f][i] = 1;
				}
			}
		}

		// Where a relocation lands: its symbol's address and the addend the compiler left in place. A reference into a
		// writable section through the section's own symbol is taken to the symbol it falls in, for a kept static.
		struct Target {
			uintptr_t address = 0;
			int64_t addend = 0;
			uint32_t symbol = 0;
			bool ok = false;
		};
		const auto targetOf = [&](size_t f, size_t s, const ObjectFile::Relocation& r) {
			Target t;
			const auto& file = files[f];
			if (r.symbol >= file.symbols.size()) {
				return t;
			}
			t.symbol = r.symbol;
			const uint8_t* site = file.data(file.sections[s]) + r.offset;
			if (r.type == kRelAddr64) {
				int64_t a;
				std::memcpy(&a, site, 8);
				t.addend = a;
			}
			else {
				int32_t a;
				std::memcpy(&a, site, 4);
				t.addend = a;
			}
			const auto& sym = file.symbols[r.symbol];
			if (sym.sectionSymbol && sym.section > 0) {
				const auto it = writableSymbols[f].find(sym.section - 1);
				if (it != writableSymbols[f].end()) {
					const auto& list = it->second;
					auto at = std::upper_bound(list.begin(), list.end(), std::make_pair(static_cast<uint32_t>(t.addend), UINT32_MAX));
					if (at != list.begin()) {
						--at;
						if (fromProgram[f][at->second]) {
							t.address = address[f][at->second];
							t.addend -= at->first;
							t.symbol = at->second;
							t.ok = true;
							return t;
						}
					}
				}
			}
			t.address = address[f][r.symbol];
			t.ok = known[f][r.symbol] != 0;
			return t;
		};

		// The program's address a symbol of the patch stands for: what it resolves to if the patch only names it, a kept
		// static's, or the program's own of its name if the patch has one too -- a function's, or data's named by its
		// contents (a string literal, a floating constant, a type's throw or type information); 0: none, or data named by
		// its declaration, whose contents may have changed.
		const auto programAddress = [&](size_t f, uint32_t i) -> uintptr_t {
			const auto& sym = files[f].symbols[i];
			if (sym.section <= 0 || fromProgram[f][i]) {
				return known[f][i] ? address[f][i] : 0;
			}
			const bool external = sym.storageClass == kClassExternal;
			if (sym.sectionSymbol || !tabled(sym.name) || (!external && sym.storageClass != kClassStatic)) {
				return 0;
			}
			const auto& section = files[f].sections[sym.section - 1];
			const std::string_view name = sym.name;
			const bool byContents = startsWith(name, "??_C@") || startsWith(name, "__real@") || startsWith(name, "__xmm@")
				|| startsWith(name, "__ymm@") || startsWith(name, "_TI") || startsWith(name, "_CTA") || startsWith(name, "_CT??")
				|| startsWith(name, "??_R");
			if (!isCode(section) && !byContents) {
				return 0;
			}
			const Table& table = external ? st.globals : st.statics[moduleOf[f]];
			const auto it = table.find(name);
			return it != table.end() && !it->second.ambiguous ? it->second.address : 0;
		};

		// Where what the old code holds at `site` reaches, as the patch's relocation `r` there would fill it; 0: not known.
		const uintptr_t imageBase = reinterpret_cast<uintptr_t>(st.base);
		const auto reachedAt = [&](const ObjectFile::Relocation& r, const uint8_t* site) -> uintptr_t {
			if (r.type == kRelAddr64) {
				uintptr_t a;
				std::memcpy(&a, site, 8);
				return a;
			}
			if (r.type == kRelAddr32Nb) {
				uint32_t rva;
				std::memcpy(&rva, site, 4);
				return imageBase + rva;
			}
			if (r.type >= kRelRel32 && r.type <= kRelRel32_5) {
				int32_t rel;
				std::memcpy(&rel, site, 4);
				return reinterpret_cast<uintptr_t>(site) + 4 + (r.type - kRelRel32) + rel;
			}
			return 0;
		};
		// Whether `length` bytes from `at` are the program's or an earlier patch's.
		const auto readable = [&](uintptr_t at, size_t length) {
			const State::Range* range = st.sectionOf(at);
			if (!range) {
				range = st.codeRangeOf(at);
			}
			return range && at + length <= range->end;
		};
		// Where a read-only data symbol of the patch ends: at the next one in its section, or the section's end.
		const auto dataEnd = [&](size_t f, size_t s, uint32_t value, bool whole) -> uint32_t {
			if (!whole) {
				const auto& list = dataStarts[f][s];
				const auto next = std::upper_bound(list.begin(), list.end(), value);
				if (next != list.end()) {
					return *next;
				}
			}
			return files[f].sections[s].size;
		};

		// Whether the old bytes at `then` are the patch's [value, end) of section `s` as it is: every byte but those its
		// relocations fill the same, and each of those reaching what the patch's would, or as good -- the program's of
		// its name, an earlier patch's copy of a function left as it was, through an incremental link's jump or an
		// import's, or read-only data the same again (a constant table, a type's table of virtual functions).
		const auto sameBytes = [&](auto& self, size_t f, size_t s, uint32_t value, uint32_t end, const uint8_t* then, int depth) -> bool {
			const auto& section = files[f].sections[s];
			const uint8_t* now = files[f].data(section);
			if (!now || end <= value) {
				return false;
			}
			std::vector<std::pair<uint32_t, uint32_t>> holes;
			for (const auto& r : section.relocations) {
				if (r.offset >= value && r.offset < end) {
					holes.emplace_back(r.offset - value, r.type == kRelAddr64 ? 8u : 4u);
				}
			}
			std::sort(holes.begin(), holes.end());
			size_t hole = 0;
			for (uint32_t i = 0; i < end - value; ++i) {
				while (hole < holes.size() && holes[hole].first + holes[hole].second <= i) {
					++hole;
				}
				if (hole < holes.size() && i >= holes[hole].first) {
					continue;
				}
				if (now[value + i] != then[i]) {
					return false;
				}
			}
			for (const auto& r : section.relocations) {
				if (r.offset < value || r.offset >= end) {
					continue;
				}
				const uint8_t* site = then + (r.offset - value);
				const Target t = targetOf(f, s, r);
				if (!t.ok) {
					return false;
				}
				uintptr_t target = t.symbol == r.symbol ? programAddress(f, t.symbol) : t.address;
				// A throw: the patch's own go through patchThrow, the program's as they did.
				if (const std::string_view name = files[f].symbols[t.symbol].name; name == "_CxxThrowException" || name == "__imp__CxxThrowException") {
					const auto it = st.globals.find(name);
					target = it != st.globals.end() && it->second.address ? it->second.address : name == "_CxxThrowException" ? exportOf(name) : 0;
				}
				if (r.type == kRelSecRel) {
					const auto expected = static_cast<uintptr_t>(static_cast<int64_t>(target) + t.addend);
					const State::Range* range = target ? st.sectionOf(expected) : nullptr;
					uint32_t offset;
					std::memcpy(&offset, site, 4);
					if (!range || range->begin + offset != expected) {
						return false;
					}
					continue;
				}
				const uintptr_t reached = reachedAt(r, site);
				if (reached == 0) {
					return false;
				}
				if (target) {
					const auto expected = static_cast<uintptr_t>(static_cast<int64_t>(target) + t.addend);
					// It, or an older one of it: a function of an earlier patch's left as the program has it, or the program's
					// own made to jump to its newer code.
					const auto sameAs = [&](uintptr_t at) {
						if (at == expected) {
							return true;
						}
						const auto chain = st.older.find(expected);
						return chain != st.older.end() && std::find(chain->second.begin(), chain->second.end(), at) != chain->second.end();
					};
					if (sameAs(reached)) {
						continue;
					}
					// Through jumps: an incremental link's table of them, a patch's put on a function, the program's own to
					// an import.
					bool through = false;
					uintptr_t at = reached;
					for (int hop = 0; hop < 4 && !through && st.codeRangeOf(at) && readable(at, 6); ++hop) {
						const auto* jump = reinterpret_cast<const uint8_t*>(at);
						if (jump[0] == 0xE9) {
							int32_t rel;
							std::memcpy(&rel, jump + 1, 4);
							at = at + 5 + rel;
						}
						else if (jump[0] == 0xEB) {
							at = at + 2 + static_cast<int8_t>(jump[1]);
						}
						else if (jump[0] == 0xFF && jump[1] == 0x25) {
							int32_t rel;
							std::memcpy(&rel, jump + 2, 4);
							const uintptr_t slot = at + 6 + rel;
							if (!readable(slot, 8)) {
								break;
							}
							std::memcpy(&at, reinterpret_cast<const void*>(slot), 8);
						}
						else {
							break;
						}
						through = sameAs(at);
					}
					if (through) {
						continue;
					}
					// An import's slot, the program's or the patch's own: holding the same.
					if (startsWith(files[f].symbols[t.symbol].name, "__imp_") && readable(reached, 8)) {
						uintptr_t a, b;
						std::memcpy(&a, reinterpret_cast<const void*>(reached), 8);
						std::memcpy(&b, reinterpret_cast<const void*>(expected), 8);
						if (a == b) {
							continue;
						}
					}
				}
				// Read-only data of the patch: the same as what the old code reaches.
				const auto& sym = files[f].symbols[t.symbol];
				if (depth > 0 && t.symbol == r.symbol && sym.section > 0 && static_cast<size_t>(sym.section) <= files[f].sections.size()) {
					const size_t ds = sym.section - 1;
					const auto& data = files[f].sections[ds];
					if (offsets[f][ds] != kNotKept && !isCode(data) && !isWritable(data) && !startsWith(data.name, ".tls")) {
						const uint32_t from = sym.sectionSymbol ? 0u : sym.value;
						const uint32_t to = dataEnd(f, ds, from, sym.sectionSymbol);
						const uintptr_t at = static_cast<uintptr_t>(static_cast<int64_t>(reached) - t.addend);
						if (to > from && readable(at, to - from)
							&& self(self, f, ds, from, to, reinterpret_cast<const uint8_t*>(at), depth - 1)) {
							continue;
						}
					}
				}
				return false;
			}
			return true;
		};
		// Whether a function of the patch is the program's at `old` as it is.
		const auto sameCode = [&](size_t f, size_t s, uint32_t value, uintptr_t old) {
			const uint32_t end = functionEnd(f, s, value, false);
			if (end <= value || end - value > st.roomAt(old)) {
				return false;
			}
			return sameBytes(sameBytes, f, s, value, end, reinterpret_cast<const uint8_t*>(old), 2);
		};

		// Each function: the same as the program's, left as it is (the patch's copy one more place a later patch makes
		// jump); otherwise the program's made to jump to it, and its older ones straight on too.
		std::vector<std::string> sharedChanged;
		for (const Function& fn : functions) {
			const auto& sym = files[fn.f].symbols[fn.symbol];
			if (fn.old && sameCode(fn.f, fn.s, sym.value, fn.old)) {
				patch->copies.emplace_back(fn.old, fn.here);
				++report.skipped;
				continue;
			}
			// The object files' own functions first, then the inline and template ones they share with others.
			const bool shared = files[fn.f].sections[fn.s].comdatSelection != 0 && files[fn.f].sections[fn.s].comdatSelection != kComdatNoDuplicates;
			(shared ? sharedChanged : report.changed).push_back((fn.old ? "" : "+ ") + plainName(sym.name));
			if (fn.old) {
				redirect(fn.old, fn.here, sym.name);
				if (const auto chain = st.older.find(fn.old); chain != st.older.end()) {
					for (uintptr_t place : chain->second) {
						redirect(place, fn.here, sym.name);
					}
				}
			}
			patch->defines.push_back({ fn.module, keepName(sym.name), Symbol{ fn.here, true } });
		}
		report.changed.insert(report.changed.end(), sharedChanged.begin(), sharedChanged.end());

		const auto thunkTo = [&](uintptr_t target) -> uintptr_t {
			if (thunks >= thunkCapacity) {
				return 0;
			}
			uint8_t* thunk = patch->memory + thunkArea + thunks++ * 16;
			thunk[0] = 0xFF; // jmp [rip+0]
			thunk[1] = 0x25;
			std::memset(thunk + 2, 0, 4);
			std::memcpy(thunk + 6, &target, 8);
			return reinterpret_cast<uintptr_t>(thunk);
		};
		std::unordered_map<uintptr_t, uintptr_t> thunkOf;
		const auto reachable = [&](uintptr_t target) -> uintptr_t {
			if (const auto it = thunkOf.find(target); it != thunkOf.end()) {
				return it->second;
			}
			const uintptr_t thunk = executable(target) ? thunkTo(target) : 0;
			thunkOf.emplace(target, thunk);
			return thunk;
		};

		const uintptr_t base = reinterpret_cast<uintptr_t>(st.base);
		for (size_t f = 0; f < n; ++f) {
			const auto& file = files[f];
			for (size_t s = 0; s < file.sections.size(); ++s) {
				if (offsets[f][s] == kNotKept || !file.data(file.sections[s])) {
					continue;
				}
				for (const auto& r : file.sections[s].relocations) {
					if (r.type == kRelAbsolute) {
						continue;
					}
					const Target t = targetOf(f, s, r);
					if (!t.ok) {
						const std::string name = r.symbol < file.symbols.size() ? file.symbols[r.symbol].name : "?";
						if (std::find(missing.begin(), missing.end(), name) == missing.end()) {
							missing.push_back(name);
							report.error("unresolved: " + plainName(name) + " (" + name + "), wanted by " + objects[f].filename().string());
						}
						continue;
					}
					uint8_t* site = patch->memory + offsets[f][s] + r.offset;
					const uintptr_t place = reinterpret_cast<uintptr_t>(site);
					const auto target = static_cast<uintptr_t>(static_cast<int64_t>(t.address) + t.addend);
					if (r.type == kRelAddr64) {
						std::memcpy(site, &target, 8);
					}
					else if (r.type == kRelAddr32) {
						if (target > UINT32_MAX) {
							report.error("a 32-bit address of " + plainName(file.symbols[t.symbol].name) + " does not fit");
							continue;
						}
						const auto value = static_cast<uint32_t>(target);
						std::memcpy(site, &value, 4);
					}
					else if (r.type == kRelAddr32Nb) {
						int64_t value = static_cast<int64_t>(target) - static_cast<int64_t>(base);
						if (value < 0 || value > INT32_MAX) {
							const uintptr_t thunk = reachable(target);
							value = static_cast<int64_t>(thunk) - static_cast<int64_t>(base);
							if (!thunk || value < 0 || value > INT32_MAX) {
								report.error(plainName(file.symbols[t.symbol].name) + " is out of reach of an offset from the program's base");
								continue;
							}
						}
						const auto rva = static_cast<uint32_t>(value);
						std::memcpy(site, &rva, 4);
					}
					else if (r.type >= kRelRel32 && r.type <= kRelRel32_5) {
						const int64_t next = static_cast<int64_t>(place) + 4 + (r.type - kRelRel32);
						int64_t value = static_cast<int64_t>(target) - next;
						if (!fitsInt32(value)) {
							const uintptr_t thunk = reachable(target);
							value = static_cast<int64_t>(thunk) - next;
							if (!thunk || !fitsInt32(value)) {
								report.error(plainName(file.symbols[t.symbol].name) + " is out of a relative reference's reach");
								continue;
							}
						}
						const auto rel = static_cast<int32_t>(value);
						std::memcpy(site, &rel, 4);
					}
					else if (r.type == kRelSecRel) {
						// The offset into the program's section it is in: a thread-local's into the thread's own block.
						const State::Range* range = st.sectionOf(target);
						if (!range) {
							report.error(plainName(file.symbols[t.symbol].name) + ": a section offset to something outside the program");
							continue;
						}
						const auto value = static_cast<uint32_t>(target - range->begin);
						std::memcpy(site, &value, 4);
					}
					else {
						report.error("relocation type " + std::to_string(r.type) + " in " + file.sections[s].name + " of "
							+ objects[f].filename().string() + " is not handled");
					}
				}
			}
		}
		if (!report.ok) {
			return {};
		}

		// The unwind data: every function of the patch, sorted, to RtlAddFunctionTable -- the program's base being what
		// the offsets are from.
		patch->table = reinterpret_cast<RUNTIME_FUNCTION*>(patch->memory + tableArea);
		for (size_t f = 0; f < n; ++f) {
			for (size_t s = 0; s < files[f].sections.size(); ++s) {
				if (offsets[f][s] == kNotKept || dropped[f][s] || files[f].sections[s].name != ".pdata") {
					continue;
				}
				const auto* entries = reinterpret_cast<const RUNTIME_FUNCTION*>(placed[f][s]);
				for (size_t e = 0; e < files[f].sections[s].size / sizeof(RUNTIME_FUNCTION); ++e) {
					const RUNTIME_FUNCTION& entry = entries[e];
					const uintptr_t begin = base + entry.BeginAddress;
					if (entry.EndAddress > entry.BeginAddress && begin >= memory && begin < memory + size) {
						patch->table[patch->tableCount++] = entry;
					}
				}
			}
		}
		std::sort(patch->table, patch->table + patch->tableCount,
			[](const RUNTIME_FUNCTION& a, const RUNTIME_FUNCTION& b) { return a.BeginAddress < b.BeginAddress; });
		if (patch->tableCount > 0) {
			patch->tableAdded = RtlAddFunctionTable(patch->table, patch->tableCount, base) != FALSE;
			if (!patch->tableAdded) {
				report.error("the new code's unwind data is not taken (RtlAddFunctionTable)");
				return {};
			}
		}

		// The dynamic initialisers to run: those of statics the patch brings. An initialiser of a static the program
		// has already ran, on the program's start.
		struct Initialiser {
			std::string_view order;
			size_t f;
			uintptr_t address;
		};
		std::vector<Initialiser> initialisers;
		for (size_t f = 0; f < n; ++f) {
			const auto& file = files[f];
			for (size_t s = 0; s < file.sections.size(); ++s) {
				const auto& section = file.sections[s];
				if (offsets[f][s] == kNotKept || dropped[f][s] || !(startsWith(section.name, ".CRT$XC") || startsWith(section.name, ".CRT$XI"))) {
					continue;
				}
				for (const auto& r : section.relocations) {
					if (r.type != kRelAddr64 || r.symbol >= file.symbols.size()) {
						continue;
					}
					const auto& init = file.symbols[r.symbol];
					if (init.section <= 0 || offsets[f][init.section - 1] == kNotKept) {
						continue;
					}
					bool fresh = false, old = false;
					const size_t is = init.section - 1;
					for (const auto& ir : file.sections[is].relocations) {
						const Target t = targetOf(f, is, ir);
						if (!t.ok || t.symbol >= file.symbols.size()) {
							continue;
						}
						const auto& target = file.symbols[t.symbol];
						if (target.section <= 0 || !isWritable(file.sections[target.section - 1])) {
							continue;
						}
						(fromProgram[f][t.symbol] ? old : fresh) = true;
					}
					if (fresh && old) {
						report.warnings.push_back(plainName(init.name) + " sets statics both old and new: not run");
					}
					else if (fresh) {
						initialisers.push_back({ section.name, f, address[f][r.symbol] });
					}
				}
			}
		}
		std::stable_sort(initialisers.begin(), initialisers.end(), [](const Initialiser& a, const Initialiser& b) { return a.order < b.order; });
		for (const auto& i : initialisers) {
			patch->initialisers.push_back(i.address);
		}

		std::sort(patch->named->code.begin(), patch->named->code.end(), [](const NamedCode& a, const NamedCode& b) { return a.begin < b.begin; });
		FlushInstructionCache(GetCurrentProcess(), patch->memory, patch->size);
		report.prepareMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
		return patch;
	}

	Patcher::Applied Patcher::apply(Patch& patch, Report& report) {
		const auto started = std::chrono::steady_clock::now();
		State& st = *mState;
		if (patch.applied) {
			return Applied::Done;
		}

		// The pages the jumps go on, writable for the moment (before any thread is held: this may allocate).
		std::vector<std::pair<uintptr_t, uintptr_t>> busy;
		busy.reserve(patch.redirects.size());
		std::vector<uintptr_t> pages;
		for (const auto& r : patch.redirects) {
			const uintptr_t first = r.form == 5 ? r.from : r.from - 5;
			const uintptr_t last = r.form == 5 ? r.from + 5 : r.from + 2;
			busy.emplace_back(first, last);
			for (uintptr_t page = first & ~uintptr_t(4095); page < last; page += 4096) {
				pages.push_back(page);
			}
		}
		std::sort(busy.begin(), busy.end());
		std::sort(pages.begin(), pages.end());
		pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
		std::vector<DWORD> protections(pages.size(), 0);
		for (size_t i = 0; i < pages.size(); ++i) {
			VirtualProtect(reinterpret_cast<void*>(pages[i]), 4096, PAGE_EXECUTE_READWRITE, &protections[i]);
		}
		const auto restore = [&] {
			for (size_t i = 0; i < pages.size(); ++i) {
				DWORD ignored;
				VirtualProtect(reinterpret_cast<void*>(pages[i]), 4096, protections[i], &ignored);
			}
		};

		// Every other thread held, none at the start of a function about to change.
		std::vector<HANDLE> threads;
		std::vector<DWORD> ids;
		threads.reserve(8192);
		ids.reserve(8192);
		const DWORD self = GetCurrentThreadId();
		const DWORD process = GetCurrentProcessId();
		for (int pass = 0; pass < 4; ++pass) {
			const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
			if (snapshot == INVALID_HANDLE_VALUE) {
				break;
			}
			bool more = false;
			THREADENTRY32 entry{ sizeof(entry) };
			for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
				if (entry.th32OwnerProcessID != process || entry.th32ThreadID == self || ids.size() == ids.capacity()
					|| std::find(ids.begin(), ids.end(), entry.th32ThreadID) != ids.end()) {
					continue;
				}
				const HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
				if (!thread) {
					continue;
				}
				if (SuspendThread(thread) == static_cast<DWORD>(-1)) {
					CloseHandle(thread);
					continue;
				}
				ids.push_back(entry.th32ThreadID);
				threads.push_back(thread);
				more = true;
			}
			CloseHandle(snapshot);
			if (!more) {
				break;
			}
		}
		const auto release = [&] {
			for (HANDLE thread : threads) {
				ResumeThread(thread);
				CloseHandle(thread);
			}
		};
		bool clear = true;
		for (HANDLE thread : threads) {
			alignas(16) CONTEXT context{};
			context.ContextFlags = CONTEXT_CONTROL;
			if (!GetThreadContext(thread, &context)) {
				continue;
			}
			const uintptr_t rip = context.Rip;
			auto at = std::upper_bound(busy.begin(), busy.end(), std::make_pair(rip, UINTPTR_MAX));
			if (at != busy.begin() && rip < std::prev(at)->second) {
				clear = false;
				break;
			}
		}
		if (!clear) {
			release();
			restore();
			return Applied::Busy;
		}
		for (const auto& r : patch.redirects) {
			auto* at = reinterpret_cast<uint8_t*>(r.from);
			if (r.form == 5) {
				const auto offset = static_cast<int32_t>(static_cast<int64_t>(r.to) - static_cast<int64_t>(r.from + 5));
				at[0] = 0xE9;
				std::memcpy(at + 1, &offset, 4);
			}
			else {
				const auto offset = static_cast<int32_t>(static_cast<int64_t>(r.to) - static_cast<int64_t>(r.from));
				at[-5] = 0xE9;
				std::memcpy(at - 4, &offset, 4);
				at[0] = 0xEB; // jmp -7, to the jump just written
				at[1] = 0xF9;
			}
		}
		FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
		release();
		restore();

		// The tables as they now are, for the next patch.
		st.names.push_back(std::move(patch.names));
		for (const auto& d : patch.defines) {
			Table& table = d.module < 0 ? st.globals : st.statics[d.module];
			table[d.name] = d.symbol;
		}
		for (const auto& r : patch.redirects) {
			auto& chain = st.older[r.to];
			chain.push_back(r.from);
			if (const auto it = st.older.find(r.from); it != st.older.end()) {
				st.older.erase(it);
			}
		}
		for (const auto& [current, copy] : patch.copies) {
			st.older[current].push_back(copy);
		}
		for (const auto& [start, room] : patch.rooms) {
			st.patchRoom[start] = room;
		}
		st.code.push_back({ reinterpret_cast<uintptr_t>(patch.memory), reinterpret_cast<uintptr_t>(patch.memory) + patch.size });
		patch.applied = true;
		patch.named->older = gNamed.load(std::memory_order_relaxed);
		gNamed.store(patch.named.release(), std::memory_order_release);
		report.redirected = static_cast<int>(patch.redirects.size());

		for (uintptr_t init : patch.initialisers) {
			try {
				reinterpret_cast<void (*)()>(init)();
				++report.initialised;
			}
			catch (...) {
				report.warnings.push_back("a new static's initialiser threw");
			}
		}
		report.applyMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
		return Applied::Done;
	}
#else
	struct Patch {};
	void PatchDeleter::operator()(Patch* patch) const {
		delete patch;
	}
	struct Patcher::State {
		std::vector<Module> modules;
	};
	Patcher::Patcher() : mState(std::make_unique<State>()) {}
	Patcher::~Patcher() = default;
	bool Patcher::open(std::string& error) {
		error = "hot patching is Windows' only";
		return false;
	}
	bool Patcher::isOpen() const {
		return false;
	}
	const std::vector<Patcher::Module>& Patcher::modules() const {
		return mState->modules;
	}
	PatchPtr Patcher::prepare(const std::vector<Rebuilt>&, Report& report) {
		report.error("hot patching is Windows' only");
		return {};
	}
	Patcher::Applied Patcher::apply(Patch&, Report&) {
		return Applied::Done;
	}
#endif
}

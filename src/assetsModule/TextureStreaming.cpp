#include "TextureStreaming.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include <json/value.h>
#include <json/writer.h>

#include "imgui.h"
#include "TextureHandler.h"
#include "TextureStreamingPlan.h"
#include "core/Engine.h"
#include "core/FileSystem.h"
#include "core/Params.h"
#include "core/Pending.h"
#include "logsModule/logger.h"
#include "multithreading/Tasks.h"

namespace AssetsModule::TextureStreaming {
	namespace {
		constexpr double kMiB = 1024.0 * 1024.0;
		// A camera that moves further than this between two frames was put somewhere (a teleport): it has no speed to lead by.
		constexpr float kJumpMetres = 50.f;
		// The camera's speed is smoothed over about this long, so a frame's hitch does not throw the lead about.
		constexpr float kSpeedSeconds = 0.5f;

		// The numbers streaming is tuned by (Params group "Textures"; their values in the application's numbers file).
		struct Tuning {
			bool& stream;
			float& budgetMiB;
			int& tail;
			int& changes;
			float& keepSeconds;
			float& leadSeconds;
			float& nearest;
			float& needScale;
			int& measureEvery;
			float& planSeconds;
		};

		Tuning& tuning() {
			static Tuning numbers{
				SFE::Params::value("Textures", "stream", true, { "Models' textures hold only the levels the screen asks of them; off: every level of every one" }),
				SFE::Params::value("Textures", "budget MiB", 1024.f, { "What the streamed textures may hold together: past it every one is asked a level coarser", 128.f, 8192.f }),
				SFE::Params::value("Textures", "tail texels", 128, { "A streamed texture's levels no larger than this are always there (read when a model loads)", 16.f, 1024.f }),
				SFE::Params::value("Textures", "changes at once", 8, { "Textures having their levels changed at once", 1.f, 64.f }),
				SFE::Params::value("Textures", "keep seconds", 30.f, { "Levels no longer asked for kept this long while the budget has room for them", 0.f, 300.f }),
				SFE::Params::value("Textures", "lead seconds", 1.5f, { "A texture asked for as if the camera were as much nearer as it moves in this long", 0.f, 5.f }),
				SFE::Params::value("Textures", "nearest metres", 0.25f, { "Nothing is asked for as if it were nearer the camera than this", 0.05f, 2.f }),
				SFE::Params::value("Textures", "need scale", 1.f, { "Texels asked for per pixel: over 1 finer than the screen, under 1 coarser", 0.25f, 4.f }),
				SFE::Params::value("Textures", "measure every", 4, { "Frames between two measures of what the scene asks for", 1.f, 60.f }),
				SFE::Params::value("Textures", "plan seconds", 0.1f, { "Seconds between two plans of what to read and let go of", 0.f, 2.f }),
			};
			return numbers;
		}

		double seconds() {
			static const auto start = std::chrono::steady_clock::now();
			return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		}

		struct Record {
			Kind kind = Kind::Whole;
			SFE::Render::TextureDesc desc; // the whole chain
			SFE::Render::TextureHandle handle;
			// Streamed: the cache file its levels are read from, and its tail, the first level always held (0: not streamed).
			std::string cached;
			uint32_t tail = 0;
			uint32_t first = 0; // the first level the device holds
			// Each make of it on the device, and each change of its levels started: a read that finds either moved on
			// was overtaken (the texture let go of and read back, its file written again) and is dropped.
			uint64_t generation = 0;
			uint64_t serial = 0;
			bool busy = false;   // its levels being changed
			uint32_t target = 0; // to start from this one
			bool reread = false; // its file was written again: what it holds to be read again
			double wanted = 0.0; // when all it held was last asked for
			float need = 0.f;    // the texels across the last plan asked for, need scale in: all its users', the seen ones'
			float seen = 0.f;
			bool pinned = false;
			uint32_t asked = 0;  // the first level the last plan asked of it

			bool streamed() const { return (kind == Kind::Model || kind == Kind::Distant) && !cached.empty() && tail > 0; }
		};

		struct MaterialUse {
			std::vector<TextureUse> uses;
			uint32_t refs = 0;
			uint32_t measuredRefs = 0;
		};

		// The four numbers a measure gives a material (measured): all its copies' pixels a UV unit and a metre cover, then
		// its seen ones'.
		using Need = std::array<float, 4>;

		std::mutex gMutex;
		std::unordered_map<Texture*, Record> gRecords;
		std::unordered_map<uint32_t, Texture*> gById;
		uint64_t gGeneration = 0;
		// The textures each model holds, by its path.
		std::unordered_map<std::string, std::vector<Texture*>> gHeld;
		std::vector<MaterialUse> gMaterials;
		// What the last measure gave each material: the pixels a unit of its UV covers, and a metre covers, at its nearest;
		// all its copies' and those seen on the last frame.
		std::vector<float> gPerUv;
		std::vector<float> gPerMetre;
		std::vector<float> gSeenPerUv;
		std::vector<float> gSeenPerMetre;
		// What each Copies told last, by its id: by material, as a measure gives it.
		std::unordered_map<uint32_t, std::unordered_map<uint32_t, Need>> gTold;
		uint32_t gCopiesMade = 0;
		// The last measure's screen and lead, what Copies are told by; and measure's frames.
		Measure gLastMeasure;
		std::atomic<uint64_t> gFrame{ 0 };
		// Textures held by a Held, by handle id: the texels across each of them holds, infinite for the whole.
		constexpr float kWhole = std::numeric_limits<float>::infinity();
		std::unordered_map<uint32_t, std::multiset<float>> gHolds;
		// The frame (SFE::Pending's) whose world the last measure read in was of, the one the last plan was made by, and the last
		// the measure was asked on: what the levels asked for take in.
		uint64_t gMeasuredOn = 0;
		std::atomic<uint64_t> gPlannedOn{ 0 };
		std::atomic<uint64_t> gLookedOn{ 0 };
		// The last plan's.
		Fit gFit;
		uint64_t gAsked = 0;
		uint64_t gStreamedHeld = 0;
		std::atomic<bool> gPlanning{ false };
		// Reads and plans on the workers not done yet, which letGoOfDevice waits for.
		std::atomic<int> gOnTheirWay{ 0 };

		// The first level a texture of this size may start at whole and keep the rest so: Direct3D makes a block
		// compressed texture only of a first level of whole 4x4 blocks, so every level down to it has to be (its sides
		// multiples of 4 << level). The coarsest of those no larger than the tail's texels, or the last of them.
		uint32_t tailOf(const uint32_t width, const uint32_t height) {
			const uint32_t most = static_cast<uint32_t>((std::max)(1, tuning().tail));
			const auto whole = [&](const uint32_t level) { return width % (4u << level) == 0 && height % (4u << level) == 0; };
			uint32_t level = 0;
			while ((std::max)(width >> level, height >> level) > most && level < 30 && whole(level + 1)) {
				++level;
			}
			return level;
		}

		Streamed streamedOf(const Record& record) {
			Streamed s;
			s.width = record.desc.width;
			s.height = record.desc.height;
			s.format = record.desc.format;
			s.levels = (std::max)(1u, record.desc.mipLevels);
			s.tail = (std::min)(record.tail, s.levels - 1);
			s.first = record.busy ? (std::min)(record.first, record.target) : record.first;
			s.busy = record.busy || record.reread;
			s.wanted = record.wanted;
			return s;
		}

		uint64_t bytesOf(const Record& record) {
			if (record.desc.dimension != SFE::Render::TextureDimension::Tex2D || record.first == 0) {
				return SFE::Render::textureBytes(record.desc);
			}
			return heldBytes(streamedOf(record), record.first);
		}

		struct Job {
			Texture* texture = nullptr;
			uint64_t generation = 0;
			uint64_t serial = 0;
			std::string cached;
			uint32_t first = 0;
			const char* name = nullptr; // what the device counts it as (TextureDesc::debugName)
		};

		// A change of a texture's levels, on a worker: its levels from `first` read from the cache and made a texture there,
		// traded with what its handle holds, and the old ones let go of once no frame in flight reads them.
		void runJob(const Job& job) {
			auto* rhi = SFE::Engine::instance()->rhi();
			SFE::Render::TextureDesc desc;
			const auto made = makeFromCache(job.cached, job.first, job.name, desc);
			std::lock_guard lock(gMutex);
			const auto it = gRecords.find(job.texture);
			const bool same = it != gRecords.end() && it->second.generation == job.generation;
			if (same) {
				it->second.busy = false;
			}
			if (!same || it->second.serial != job.serial) {
				if (made) {
					rhi->destroyTexture(made);
				}
				return;
			}
			auto& record = it->second;
			if (!made || desc.width != record.desc.width || desc.height != record.desc.height || desc.format != record.desc.format) {
				if (made) {
					rhi->destroyTexture(made);
				}
				// Its cache gone or another picture's: it keeps what it holds and is streamed no more.
				SFE::LogsModule::Logger::LOG_WARNING("TextureStreaming: %s has no levels from %u in %s; left as it is", job.texture->assetPath.c_str(),
					job.first, job.cached.c_str());
				record.cached.clear();
				return;
			}
			rhi->exchangeTextures(record.handle, made);
			rhi->destroyTexture(made);
			record.first = job.first;
		}

		// What to read and let go of next, from the last measure and what holds the materials: on a worker.
		void planStep() {
			auto& numbers = tuning();
			const double now = seconds();
			std::vector<Job> jobs;
			{
				std::lock_guard lock(gMutex);
				const uint64_t takesIn = gMeasuredOn;
				// By texture: what all its users ask for, and its seen ones.
				std::unordered_map<uint32_t, std::pair<float, float>> needs;
				std::unordered_set<uint32_t> pinned;
				// What the passes told of the copies they draw themselves, the most of them all for each material.
				std::unordered_map<uint32_t, Need> told;
				for (const auto& [copies, materials] : gTold) {
					for (const auto& [index, need] : materials) {
						auto& most = told[index];
						for (size_t i = 0; i < most.size(); ++i) {
							most[i] = (std::max)(most[i], need[i]);
						}
					}
				}
				for (size_t index = 0; index < gMaterials.size(); ++index) {
					const auto& material = gMaterials[index];
					if (material.refs == 0) {
						continue;
					}
					const bool pins = material.refs > material.measuredRefs;
					const auto byPass = told.find(static_cast<uint32_t>(index));
					const auto at = [&](const std::vector<float>& measured, const size_t word) {
						return (std::max)(index < measured.size() ? measured[index] : 0.f, byPass != told.end() ? byPass->second[word] : 0.f);
					};
					const float perUv = at(gPerUv, 0);
					const float perMetre = at(gPerMetre, 1);
					const float seenPerUv = at(gSeenPerUv, 2);
					const float seenPerMetre = at(gSeenPerMetre, 3);
					for (const auto& use : material.uses) {
						if (pins) {
							pinned.insert(use.texture);
							continue;
						}
						const float need = (std::max)(perUv * use.perUv, perMetre * use.perMetre) * numbers.needScale;
						const float seen = (std::max)(seenPerUv * use.perUv, seenPerMetre * use.perMetre) * numbers.needScale;
						if (std::isfinite(need) && need > 0.f) {
							auto& most = needs[use.texture];
							most.first = (std::max)(most.first, need);
							most.second = (std::max)(most.second, std::isfinite(seen) ? (std::min)(seen, need) : 0.f);
						}
					}
				}
				std::vector<std::pair<Texture*, Record*>> records;
				std::vector<Streamed> streamed;
				for (auto& [texture, record] : gRecords) {
					if (!record.streamed()) {
						continue;
					}
					auto s = streamedOf(record);
					const auto need = needs.find(record.handle.id);
					s.need = need != needs.end() ? need->second.first : 0.f;
					s.seen = need != needs.end() ? need->second.second : 0.f;
					const auto hold = gHolds.find(record.handle.id);
					s.held = hold != gHolds.end() ? *hold->second.rbegin() : 0.f;
					s.pinned = !numbers.stream || s.held == kWhole || pinned.contains(record.handle.id);
					records.emplace_back(texture, &record);
					streamed.push_back(s);
				}
				PlanSettings settings;
				settings.budget = static_cast<uint64_t>((std::max)(0.f, numbers.budgetMiB) * kMiB);
				settings.maxChanges = static_cast<uint32_t>((std::max)(1, numbers.changes));
				settings.keepSeconds = numbers.keepSeconds;
				const auto planned = plan(streamed, settings, gFit, now);
				gFit = planned.fit;
				gAsked = planned.asked;
				gStreamedHeld = planned.held;
				for (size_t i = 0; i < records.size(); ++i) {
					auto& record = *records[i].second;
					record.need = streamed[i].need;
					record.seen = streamed[i].seen;
					record.pinned = streamed[i].pinned;
					record.asked = wantedLevel(streamed[i], planned.fit);
					if (record.asked <= streamed[i].first) {
						record.wanted = now;
					}
				}
				const auto start = [&](Record& record, Texture* texture, const uint32_t first) {
					record.busy = true;
					record.target = first;
					record.reread = false;
					jobs.push_back({ texture, record.generation, ++record.serial, record.cached, first, record.desc.debugName });
				};
				for (const auto& change : planned.changes) {
					const auto& [texture, record] = records[change.texture];
					start(*record, texture, change.first);
				}
				// A file written again: what it holds read again from its new cache, whatever else is under way.
				for (auto& [texture, record] : gRecords) {
					if (record.reread && !record.busy && record.streamed()) {
						start(record, texture, record.first);
					}
				}
				gPlannedOn.store(takesIn);
			}
			for (const auto& job : jobs) {
				++gOnTheirWay;
				const auto handle = SFE::Tasks::run([job] {
					runJob(job);
					--gOnTheirWay;
				}, SFE::Tasks::Priority::Background, "Texture streaming read");
				if (!handle.valid()) {
					--gOnTheirWay;
					// The workers are stopping: nothing changes any more.
					std::lock_guard lock(gMutex);
					if (const auto it = gRecords.find(job.texture); it != gRecords.end() && it->second.serial == job.serial) {
						it->second.busy = false;
					}
				}
			}
		}

		// A plan started on a worker every Params Textures/plan seconds, one at a time.
		void maybePlan() {
			static double last = -1.0;
			const double now = seconds();
			if (last >= 0.0 && now - last < tuning().planSeconds) {
				return;
			}
			if (gPlanning.exchange(true)) {
				return;
			}
			last = now;
			++gOnTheirWay;
			const auto handle = SFE::Tasks::run([] {
				planStep();
				gPlanning = false;
				--gOnTheirWay;
			}, SFE::Tasks::Priority::Background, "Texture streaming plan");
			if (!handle.valid()) {
				gPlanning = false;
				--gOnTheirWay;
			}
		}

		const char* formatName(const SFE::Render::TextureFormat format) {
			using SFE::Render::TextureFormat;
			switch (format) {
			case TextureFormat::BC7_UNORM:
			case TextureFormat::BC7_SRGB: return "BC7";
			case TextureFormat::BC4_UNORM: return "BC4";
			case TextureFormat::RGBA8: return "RGBA8";
			case TextureFormat::SRGB8_ALPHA8: return "SRGB8_A8";
			case TextureFormat::RGB8: return "RGB8";
			case TextureFormat::RG8: return "RG8";
			case TextureFormat::R8: return "R8";
			case TextureFormat::RGBA16F: return "RGBA16F";
			case TextureFormat::R16F: return "R16F";
			case TextureFormat::R32F: return "R32F";
			default: return "other";
			}
		}

		double mib(const uint64_t bytes) {
			return static_cast<double>(bytes) / kMiB;
		}

		const char* roleName(const SFE::Render::RenderHardwareInterface::TextureRole role) {
			using Role = SFE::Render::RenderHardwareInterface::TextureRole;
			return role == Role::Target ? "target" : role == Role::Depth ? "depth" : "sampled";
		}

		// Every texture on the device by what it is (RenderHardwareInterface::textureGroups): none without an RHI.
		std::vector<SFE::Render::RenderHardwareInterface::TextureGroup> groups() {
			const auto* engine = SFE::Engine::instance();
			return engine && engine->rhi() ? engine->rhi()->textureGroups() : std::vector<SFE::Render::RenderHardwareInterface::TextureGroup>{};
		}

		// A file's path as the content names it: under the content root or the engine's, from there; any other as it is.
		std::string contentPath(const std::string& path) {
			const std::filesystem::path file(path);
			if (!file.is_absolute()) {
				return path;
			}
			for (const auto* base : { &SFE::FileSystem::root(), &SFE::FileSystem::engineRoot() }) {
				if (base->empty()) {
					continue;
				}
				const auto relative = file.lexically_normal().lexically_relative(base->lexically_normal());
				if (!relative.empty() && *relative.begin() != "..") {
					return relative.generic_string();
				}
			}
			return file.generic_string();
		}

		// The sums the bridge and the window show: by kind, by folder, all of them, and the RHI's own count of textures,
		// the rest of which passes made themselves.
		struct Sums {
			std::array<uint64_t, 4> byKind{};
			std::array<size_t, 4> countByKind{};
			std::vector<std::tuple<std::string, uint64_t, size_t>> byFolder; // folder, bytes, textures; the largest first
			uint64_t total = 0;
			uint64_t whole = 0;
			uint64_t device = 0;   // the RHI's textures
			uint64_t streamed = 0; // what the streamed ones hold
			size_t streamedCount = 0;
			size_t pinnedCount = 0;
		};

		Sums sum(const std::vector<Row>& rows) {
			Sums sums;
			std::map<std::string, std::pair<uint64_t, size_t>> folders;
			for (const auto& row : rows) {
				sums.byKind[static_cast<size_t>(row.kind)] += row.bytes;
				++sums.countByKind[static_cast<size_t>(row.kind)];
				sums.total += row.bytes;
				sums.whole += row.wholeBytes;
				if (row.streamed) {
					sums.streamed += row.bytes;
					++sums.streamedCount;
					sums.pinnedCount += row.pinned ? 1 : 0;
				}
				auto& folder = folders[folderOf(row.path)];
				folder.first += row.bytes;
				++folder.second;
			}
			for (const auto& [name, value] : folders) {
				sums.byFolder.emplace_back(name, value.first, value.second);
			}
			std::sort(sums.byFolder.begin(), sums.byFolder.end(), [](const auto& a, const auto& b) { return std::get<1>(a) > std::get<1>(b); });
			if (const auto* engine = SFE::Engine::instance(); engine && engine->rhi()) {
				sums.device = engine->rhi()->gpuMemory().textures;
			}
			return sums;
		}

		struct Status {
			bool on = false;
			Fit fit;
			uint64_t asked = 0;
			uint64_t budget = 0;
			size_t busy = 0;
			size_t pending = 0;
		};

		Status status() {
			Status out;
			out.on = tuning().stream;
			out.budget = static_cast<uint64_t>((std::max)(0.f, tuning().budgetMiB) * kMiB);
			std::lock_guard lock(gMutex);
			out.fit = gFit;
			out.asked = gAsked;
			for (const auto& [texture, record] : gRecords) {
				if (!record.streamed()) {
					continue;
				}
				out.busy += record.busy ? 1 : 0;
				// Shown coarser than asked, or to be read again; levels no longer asked for, kept a while (keep seconds) and
				// let go of, are not waited for: what is shown is as fine as asked meanwhile.
				out.pending += record.reread || record.asked < record.first ? 1 : 0;
			}
			return out;
		}
	}

	const char* kindName(const Kind kind) {
		switch (kind) {
		case Kind::Whole: return "whole";
		case Kind::Array: return "array";
		case Kind::Distant: return "distant";
		case Kind::Model: return "model";
		}
		return "?";
	}

	void made(Texture& texture, const SFE::Render::TextureDesc& desc, const Kind kind, const uint32_t first, const std::string& cached) {
		std::lock_guard lock(gMutex);
		auto& record = gRecords[&texture];
		if (record.handle && record.handle.id != texture.texture.id) {
			gById.erase(record.handle.id);
		}
		record = {};
		record.kind = kind;
		record.desc = desc;
		record.desc.mipLevels = SFE::Render::madeMipLevels(desc);
		record.handle = texture.texture;
		record.first = (std::min)(first, record.desc.mipLevels - 1);
		record.generation = ++gGeneration;
		record.wanted = seconds();
		if ((kind == Kind::Model || kind == Kind::Distant) && !cached.empty() && desc.dimension == SFE::Render::TextureDimension::Tex2D) {
			record.cached = cached;
			record.tail = (std::max)(record.first, (std::min)(tailOf(desc.width, desc.height), record.desc.mipLevels - 1));
		}
		record.asked = record.first;
		gById[record.handle.id] = &texture;
	}

	void released(Texture& texture) {
		std::lock_guard lock(gMutex);
		if (const auto it = gRecords.find(&texture); it != gRecords.end()) {
			if (const auto byId = gById.find(it->second.handle.id); byId != gById.end() && byId->second == &texture) {
				gById.erase(byId);
			}
			gRecords.erase(it);
		}
	}

	void letGoOfDevice() {
		// A plan starts reads as it ends: both waited for, the workers doing what is queued meanwhile.
		while (gOnTheirWay.load() > 0) {
			SFE::Tasks::pump();
			std::this_thread::yield();
		}
		std::lock_guard lock(gMutex);
		gRecords.clear();
		gById.clear();
		gHolds.clear();
		gTold.clear();
		gMaterials.clear();
	}

	void heldBy(const std::string& model, const std::vector<Texture*>& textures) {
		std::lock_guard lock(gMutex);
		if (textures.empty()) {
			gHeld.erase(model);
		}
		else {
			gHeld[model] = textures;
		}
	}

	uint32_t firstMade(const uint32_t width, const uint32_t height) {
		return tuning().stream ? tailOf(width, height) : 0u;
	}

	bool reread(Texture& texture, const std::string& cached) {
		std::lock_guard lock(gMutex);
		const auto it = gRecords.find(&texture);
		if (it == gRecords.end() || !it->second.streamed() || cached.empty()) {
			return false;
		}
		it->second.cached = cached;
		it->second.reread = true;
		// A read under way is of the old file: dropped when it is done.
		++it->second.serial;
		return true;
	}

	void material(const uint32_t index, std::vector<TextureUse> uses) {
		std::lock_guard lock(gMutex);
		if (index >= gMaterials.size()) {
			gMaterials.resize(index + 1);
		}
		gMaterials[index].uses = std::move(uses);
	}

	void materialHeld(const uint32_t index, const uint32_t refs, const uint32_t measuredRefs) {
		std::lock_guard lock(gMutex);
		if (index >= gMaterials.size()) {
			gMaterials.resize(index + 1);
		}
		auto& material = gMaterials[index];
		material.refs = refs;
		material.measuredRefs = (std::min)(measuredRefs, refs);
		if (refs == 0) {
			material.uses.clear();
		}
	}

	Measure measure(const float eye[3], const float pixelsPerMetre) {
		static std::array<float, 3> last{};
		static double lastTime = -1.0;
		static float speed = 0.f;
		auto& numbers = tuning();
		const double now = seconds();
		if (lastTime >= 0.0) {
			const float dt = static_cast<float>(now - lastTime);
			const float moved = std::sqrt((eye[0] - last[0]) * (eye[0] - last[0]) + (eye[1] - last[1]) * (eye[1] - last[1])
				+ (eye[2] - last[2]) * (eye[2] - last[2]));
			if (moved > kJumpMetres) {
				speed = 0.f;
			}
			else if (dt > 0.f) {
				speed += (moved / dt - speed) * (std::min)(1.f, dt / kSpeedSeconds);
			}
		}
		last = { eye[0], eye[1], eye[2] };
		lastTime = now;

		Measure out;
		std::copy_n(eye, 3, out.eye);
		out.pixelsPerMetre = pixelsPerMetre;
		out.lead = speed * (std::max)(0.f, numbers.leadSeconds);
		out.nearest = (std::max)(0.01f, numbers.nearest);
		const uint64_t frame = ++gFrame;
		gLookedOn.store(SFE::Pending::drawn());
		{
			std::lock_guard lock(gMutex);
			gLastMeasure = out;
			if (numbers.stream && frame % static_cast<uint64_t>((std::max)(1, numbers.measureEvery)) == 0) {
				out.materials = static_cast<uint32_t>(gMaterials.size());
				// None to measure: what none asks for is known now.
				if (gMaterials.empty()) {
					gMeasuredOn = SFE::Pending::drawn();
				}
			}
		}
		maybePlan();
		return out;
	}

	void unmeasured(const uint64_t frame) {
		std::lock_guard lock(gMutex);
		gMeasuredOn = frame;
	}

	void measured(const uint32_t* words, const uint32_t count, const uint64_t frame) {
		std::lock_guard lock(gMutex);
		gMeasuredOn = frame;
		// Four words a material (gpu_need.cs): all its copies' pixels a UV unit and a metre cover, then its seen ones'.
		const uint32_t materials = count / 4;
		for (auto* measured : { &gPerUv, &gPerMetre, &gSeenPerUv, &gSeenPerMetre }) {
			measured->resize(materials);
		}
		for (uint32_t i = 0; i < materials; ++i) {
			std::memcpy(&gPerUv[i], &words[4 * i], sizeof(float));
			std::memcpy(&gPerMetre[i], &words[4 * i + 1], sizeof(float));
			std::memcpy(&gSeenPerUv[i], &words[4 * i + 2], sizeof(float));
			std::memcpy(&gSeenPerMetre[i], &words[4 * i + 3], sizeof(float));
		}
	}

	Copies::Copies() {
		std::lock_guard lock(gMutex);
		mId = ++gCopiesMade;
	}

	Copies::~Copies() {
		std::lock_guard lock(gMutex);
		gTold.erase(mId);
	}

	bool Copies::due() const {
		const auto& numbers = tuning();
		return numbers.stream && (mTold == 0 || gFrame.load() >= mTold + static_cast<uint64_t>((std::max)(1, numbers.measureEvery)));
	}

	void Copies::tell(const std::vector<Copy>& copies) {
		mTold = (std::max<uint64_t>)(1, gFrame.load());
		std::lock_guard lock(gMutex);
		auto& told = gTold[mId];
		told.clear();
		const auto& screen = gLastMeasure;
		// As gpu_need.cs has a scene's copy: nearer by the lead, never nearer than the nearest.
		const auto pixels = [&](const float distance, const float metresPerUv, const float scale) {
			return distance < 0.f || screen.pixelsPerMetre <= 0.f ? 0.f
				: pixelsPerUv(distance - screen.lead, screen.nearest, screen.pixelsPerMetre, metresPerUv, scale);
		};
		for (const auto& copy : copies) {
			const Need need{ pixels(copy.distance, copy.metresPerUv, copy.scale), pixels(copy.distance, 1.f, 1.f),
				pixels(copy.seen, copy.metresPerUv, copy.scale), pixels(copy.seen, 1.f, 1.f) };
			auto& most = told[copy.material];
			for (size_t i = 0; i < most.size(); ++i) {
				most[i] = (std::max)(most[i], std::isfinite(need[i]) ? need[i] : 0.f);
			}
		}
	}

	Held::Held(const std::vector<SFE::Render::TextureHandle>& textures) {
		std::lock_guard lock(gMutex);
		for (const auto& texture : textures) {
			if (texture) {
				mTextures.emplace_back(texture.id, kWhole);
				gHolds[texture.id].insert(kWhole);
			}
		}
	}

	Held::Held(const std::vector<Drawn>& materials) {
		const float scale = tuning().needScale;
		std::lock_guard lock(gMutex);
		for (const auto& drawn : materials) {
			if (drawn.material >= gMaterials.size()) {
				continue;
			}
			for (const auto& use : gMaterials[drawn.material].uses) {
				const float texels = (std::max)(drawn.perUv * use.perUv, drawn.perMetre * use.perMetre) * scale;
				if (std::isfinite(texels) && texels > 0.f) {
					mTextures.emplace_back(use.texture, texels);
					gHolds[use.texture].insert(texels);
				}
			}
		}
	}

	Held::~Held() {
		release();
	}

	Held::Held(Held&& other) noexcept : mTextures(std::move(other.mTextures)) {
		other.mTextures.clear();
	}

	Held& Held::operator=(Held&& other) noexcept {
		if (this != &other) {
			release();
			mTextures = std::move(other.mTextures);
			other.mTextures.clear();
		}
		return *this;
	}

	bool Held::ready() const {
		std::lock_guard lock(gMutex);
		for (const auto& [id, texels] : mTextures) {
			const auto it = gById.find(id);
			if (it == gById.end()) {
				continue;
			}
			const auto record = gRecords.find(it->second);
			if (record == gRecords.end() || !record->second.streamed()) {
				continue;
			}
			// Coarsened by a change on its way, or made so far off: not till it is read again.
			const auto& held = record->second;
			const uint32_t first = held.busy ? (std::max)(held.first, held.target) : held.first;
			if (first > levelFor(streamedOf(held), texels)) {
				return false;
			}
		}
		return true;
	}

	void Held::release() {
		if (mTextures.empty()) {
			return;
		}
		std::lock_guard lock(gMutex);
		for (const auto& [id, texels] : mTextures) {
			const auto it = gHolds.find(id);
			if (it == gHolds.end()) {
				continue;
			}
			if (const auto one = it->second.find(texels); one != it->second.end()) {
				it->second.erase(one);
			}
			if (it->second.empty()) {
				gHolds.erase(it);
			}
		}
		mTextures.clear();
	}

	size_t pending() {
		return status().pending;
	}

	namespace {
		// The levels on their way and asked for, told to what waits for the picture (SFE::Pending), by the last plan, whose
		// measure's frame they take in while the frames are measured; with streaming off, or no frame measured (none is
		// drawn), every level is as asked for.
		const SFE::Pending::Source gPending("textures", [] { return pending(); }, [] {
			return !tuning().stream || SFE::Pending::onDevice(gLookedOn.load()) == SFE::Pending::kCurrent ? SFE::Pending::kCurrent
				: gPlannedOn.load();
		});
	}

	std::string folderOf(const std::string& path) {
		size_t slash = path.find_first_of("/\\");
		if (slash == std::string::npos) {
			return ".";
		}
		const size_t second = path.find_first_of("/\\", slash + 1);
		return second == std::string::npos ? path.substr(0, slash) : path.substr(0, second);
	}

	std::vector<Row> rows() {
		std::vector<Row> out;
		std::lock_guard lock(gMutex);
		std::unordered_map<const Texture*, std::vector<std::string>> models;
		for (const auto& [model, textures] : gHeld) {
			for (const auto* texture : textures) {
				models[texture].push_back(contentPath(model));
			}
		}
		out.reserve(gRecords.size());
		for (const auto& [texture, record] : gRecords) {
			Row row;
			row.path = contentPath(texture->assetPath);
			row.kind = record.kind;
			row.width = record.desc.width;
			row.height = record.desc.height;
			row.layers = record.desc.dimension == SFE::Render::TextureDimension::Array ? (std::max)(record.desc.depth, record.desc.arrayLayers) : 1u;
			row.levels = record.desc.mipLevels;
			row.first = record.first;
			row.streamed = record.streamed();
			row.wanted = row.streamed ? record.asked : 0;
			row.need = row.streamed ? record.need : 0.f;
			row.seen = row.streamed ? record.seen : 0.f;
			row.pinned = row.streamed && record.pinned;
			row.format = record.desc.format;
			row.wholeBytes = SFE::Render::textureBytes(record.desc);
			row.bytes = bytesOf(record);
			if (const auto it = models.find(texture); it != models.end()) {
				row.models = it->second;
				std::sort(row.models.begin(), row.models.end());
			}
			out.push_back(std::move(row));
		}
		std::sort(out.begin(), out.end(), [](const Row& a, const Row& b) { return a.bytes != b.bytes ? a.bytes > b.bytes : a.path < b.path; });
		return out;
	}

	const char* commandHelp() {
		return "The textures read from image files that are on the device (AssetsModule::TextureStreaming), the largest first, as "
			"JSON: \"totalMiB\" what they take, \"wholeMiB\" what they would with every level, \"deviceMiB\" all the RHI's sampled "
			"textures (the rest, \"otherMiB\", made by passes themselves), \"byKind\" (whole: no model's; array; distant: a model's "
			"small levels' copy; model: a model's material texture), \"byFolder\" (the file's first two folders), \"streaming\" (on, "
			"the budget and what the streamed textures hold and ask for, the shares of the needs held to fit it (\"fitSeen\" "
			"of what the users seen on the last frame ask for, \"fitUnseen\" of what all do: these give way first; 1 whole), the "
			"changes under way and those still to make), and \"textures\": each with its \"path\", \"kind\", \"size\", "
			"\"format\", \"levels\" in its chain, \"first\" level on the device, \"wanted\" the first one asked for, \"need\" "
			"and \"seen\" the texels across all its users and its seen ones ask for (streamed only), \"pinned\" held whole, "
			"\"mib\" now and \"wholeMib\" with every level, and the \"models\" holding it. And \"byName\": every texture on the "
			"device, the passes' own and their targets too, by the name it was made with (TextureDesc::debugName; those read "
			"from files under one name a kind), with its \"use\" (sampled, target, depth), \"count\" and \"mib\"; "
			"\"targetsMiB\" and \"depthMiB\" the rest of the device's textures. {\"top\": 40} how many textures (0 all), "
			"{\"filter\": \"props\"} only those whose path has it.";
	}

	std::string command(const Json::Value& args) {
		const auto all = rows();
		const auto sums = sum(all);
		const auto state = status();
		const int top = args.isObject() ? args.get("top", 40).asInt() : 40;
		const std::string filter = args.isObject() ? args.get("filter", "").asString() : std::string{};

		Json::Value out;
		out["count"] = static_cast<Json::UInt64>(all.size());
		out["totalMiB"] = mib(sums.total);
		out["wholeMiB"] = mib(sums.whole);
		out["deviceMiB"] = mib(sums.device);
		out["otherMiB"] = mib(sums.device > sums.total ? sums.device - sums.total : 0);
		for (size_t kind = 0; kind < sums.byKind.size(); ++kind) {
			auto& entry = out["byKind"][kindName(static_cast<Kind>(kind))];
			entry["mib"] = mib(sums.byKind[kind]);
			entry["count"] = static_cast<Json::UInt64>(sums.countByKind[kind]);
		}
		auto& streaming = out["streaming"];
		streaming["on"] = state.on;
		streaming["budgetMiB"] = mib(state.budget);
		streaming["heldMiB"] = mib(sums.streamed);
		streaming["askedMiB"] = mib(state.asked);
		streaming["fitSeen"] = state.fit.seen;
		streaming["fitUnseen"] = state.fit.unseen;
		streaming["textures"] = static_cast<Json::UInt64>(sums.streamedCount);
		streaming["pinned"] = static_cast<Json::UInt64>(sums.pinnedCount);
		streaming["busy"] = static_cast<Json::UInt64>(state.busy);
		streaming["pending"] = static_cast<Json::UInt64>(state.pending);
		auto& byName = out["byName"];
		byName = Json::arrayValue;
		for (const auto& group : groups()) {
			Json::Value one;
			one["name"] = group.name;
			one["use"] = roleName(group.role);
			one["count"] = group.count;
			one["mib"] = mib(group.bytes);
			byName.append(one);
		}
		if (const auto* engine = SFE::Engine::instance(); engine && engine->rhi()) {
			const auto memory = engine->rhi()->gpuMemory();
			out["targetsMiB"] = mib(memory.targets);
			out["depthMiB"] = mib(memory.depth);
		}
		auto& folders = out["byFolder"];
		folders = Json::arrayValue;
		for (const auto& [name, bytes, count] : sums.byFolder) {
			Json::Value folder;
			folder["folder"] = name;
			folder["mib"] = mib(bytes);
			folder["count"] = static_cast<Json::UInt64>(count);
			folders.append(folder);
		}
		auto& textures = out["textures"];
		textures = Json::arrayValue;
		int listed = 0;
		for (const auto& row : all) {
			if (!filter.empty() && row.path.find(filter) == std::string::npos) {
				continue;
			}
			if (top > 0 && listed >= top) {
				break;
			}
			++listed;
			Json::Value one;
			one["path"] = row.path;
			one["kind"] = kindName(row.kind);
			one["size"] = std::format("{}x{}{}", row.width, row.height, row.layers > 1 ? std::format("x{}", row.layers) : std::string{});
			one["format"] = formatName(row.format);
			one["levels"] = row.levels;
			one["first"] = row.first;
			if (row.streamed) {
				one["wanted"] = row.wanted;
				if (row.streamed) {
					one["need"] = row.need;
					one["seen"] = row.seen;
				}
				one["pinned"] = row.pinned;
			}
			one["mib"] = mib(row.bytes);
			one["wholeMib"] = mib(row.wholeBytes);
			auto& models = one["models"];
			models = Json::arrayValue;
			for (const auto& model : row.models) {
				models.append(model);
			}
			textures.append(one);
		}
		Json::StreamWriterBuilder writer;
		writer["indentation"] = "";
		writer["precision"] = 4;
		writer["precisionType"] = "significant";
		return Json::writeString(writer, out);
	}

	void panel() {
		static char filter[128] = "";
		static int top = 60;
		const auto all = rows();
		const auto sums = sum(all);
		const auto state = status();
		ImGui::Text("%zu textures from files: %.0f MiB (all levels %.0f); device textures %.0f MiB", all.size(), mib(sums.total),
			mib(sums.whole), mib(sums.device));
		ImGui::Text("Streaming %s: %zu textures hold %.0f MiB, ask %.0f of %.0f MiB, needs held: seen %.0f%%, unseen %.0f%%; "
			"%zu pinned, %zu changing, %zu to change", state.on ? "on" : "off", sums.streamedCount, mib(sums.streamed), mib(state.asked),
			mib(state.budget), state.fit.seen * 100.f, state.fit.unseen * 100.f, sums.pinnedCount, state.busy, state.pending);
		for (size_t kind = 0; kind < sums.byKind.size(); ++kind) {
			ImGui::Text("  %-8s %5zu  %7.1f MiB", kindName(static_cast<Kind>(kind)), sums.countByKind[kind], mib(sums.byKind[kind]));
		}
		if (ImGui::CollapsingHeader("By folder")) {
			for (const auto& [name, bytes, count] : sums.byFolder) {
				ImGui::Text("%8.1f MiB %5zu  %s", mib(bytes), count, name.c_str());
			}
		}
		if (ImGui::CollapsingHeader("Every texture on the device by name")) {
			for (const auto& group : groups()) {
				ImGui::Text("%8.1f MiB %5u  %-7s %s", mib(group.bytes), group.count, roleName(group.role), group.name.c_str());
			}
		}
		ImGui::InputText("filter", filter, sizeof(filter));
		ImGui::SliderInt("shown", &top, 10, 500);
		constexpr ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV;
		if (ImGui::BeginTable("textures", 6, flags)) {
			ImGui::TableSetupScrollFreeze(0, 1);
			ImGui::TableSetupColumn("MiB");
			ImGui::TableSetupColumn("size");
			ImGui::TableSetupColumn("levels");
			ImGui::TableSetupColumn("kind");
			ImGui::TableSetupColumn("path", ImGuiTableColumnFlags_WidthStretch);
			ImGui::TableSetupColumn("models", ImGuiTableColumnFlags_WidthStretch);
			ImGui::TableHeadersRow();
			int shown = 0;
			for (const auto& row : all) {
				if (filter[0] && row.path.find(filter) == std::string::npos) {
					continue;
				}
				if (shown++ >= top) {
					break;
				}
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::Text("%.1f", mib(row.bytes));
				ImGui::TableNextColumn();
				ImGui::Text("%ux%u %s", (std::max)(1u, row.width >> row.first), (std::max)(1u, row.height >> row.first), formatName(row.format));
				ImGui::TableNextColumn();
				if (row.streamed) {
					ImGui::Text("%u..%u (asks %u)%s", row.first, row.levels - 1, row.wanted, row.pinned ? " pinned" : "");
				}
				else {
					ImGui::Text("%u..%u", row.first, row.levels - 1);
				}
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(kindName(row.kind));
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(row.path.c_str());
				ImGui::TableNextColumn();
				if (!row.models.empty()) {
					ImGui::Text("%s%s", row.models.front().c_str(), row.models.size() > 1 ? std::format(" +{}", row.models.size() - 1).c_str() : "");
				}
			}
			ImGui::EndTable();
		}
	}
}

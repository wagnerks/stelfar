#include "renderModule/WaterWaves.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>

#include "core/Engine.h"
#include "core/Params.h"

namespace SFE::Render::WaterWaves {
	namespace {
		constexpr float kG = 9.81f;
		constexpr float kPi = 3.14159265f;
		// The spread over directions: cos^(2s) of half the angle off the wind, s this (a wind sea's near its peak is
		// narrower, its short waves wider; one for all).
		constexpr float kSpread = 4.f;
		// A train with less of its band than this is left out, faded out above it so none drops in or out at once.
		constexpr float kLeast = 0.03f;
		// gF/U^2 past which the sea is fully grown: JONSWAP's height there is Pierson-Moskowitz's 0.21 U^2 / g.
		constexpr float kGrown = 17000.f;

		float hashed(uint32_t n) {
			n ^= n >> 16;
			n *= 0x7feb352du;
			n ^= n >> 15;
			n *= 0x846ca68bu;
			n ^= n >> 16;
			return static_cast<float>(n & 0xffffffu) / static_cast<float>(0x1000000u);
		}

		// The angle between two directions, -pi..pi.
		float between(const float a, const float b) {
			float d = std::fmod(a - b, 2.f * kPi);
			if (d > kPi) {
				d -= 2.f * kPi;
			}
			if (d < -kPi) {
				d += 2.f * kPi;
			}
			return d;
		}

		std::mutex gMutex;
		Field gNow;
		std::atomic<uint64_t> gRaised{ 0 };

		// The wake's V: tan of its arms' angle off the track, 1 / sqrt(8) (19.47 degrees).
		constexpr float kCusp = 0.35355339f;
		// How high a wake starts at the hump, of what leaves it's displacement over its length squared: a small boat's, half a
		// tonne on 5 m near the hump, 0.2-0.3 m from crest to trough 10 m out from its track.
		constexpr float kWakeGain = 14.f;
		// Slower than this nothing leaves a wake (its waves would be ripples a few centimetres long), metres a second.
		constexpr float kSlowest = 0.3f;
		// Moved farther than this between two tellings, it was put there, not gone there: its wake starts anew.
		constexpr float kWakeJump = 10.f;
		// The waves' clock wraps at an hour (clock()).
		constexpr float kWrap = 3600.f;

		float smooth(const float from, const float to, const float x) {
			const float t = std::clamp((x - from) / (to - from), 0.f, 1.f);
			return t * t * (3.f - 2.f * t);
		}

		float ageOf(const float seconds, const float time) {
			const float age = seconds - time;
			return age < 0.f ? age + kWrap : age;
		}

		// One of Kelvin's two systems of waves at a place: its phase there, its height of the place's envelope, and its
		// wavenumber back along the track and out from it (radians a metre).
		struct System {
			float phase = 0.f;
			float weight = 0.f;
			float back = 0.f;
			float out = 0.f;
		};

		// Both at a place `back` metres behind the source and `aside` out of its track, the source's waves' wavenumber
		// k0 = g / U^2. A wave running at an angle th off the track stands still behind it if it runs as fast as the source
		// goes its way, U cos th: its wavenumber k0 sec^2 th, its phase at the place k0 sec^2 th (back cos th - aside sin th);
		// of all the ways those that reach the place are where that phase stands still with th, tan th of 2 r tan^2 th - tan th
		// + r = 0, r = aside / back (none past r = 1 / sqrt(8): outside the V, where its phase is taken as at the arm's). Each
		// is as high as 1 / sqrt of its phase's curvature there (stationary phase), on the track the transverse wave's 1.
		std::array<System, 2> kelvin(const float back, const float aside, const float k0) {
			std::array<System, 2> out{};
			// The least curvature of a system's phase over its way taken: along the arms, where the two meet, it has none and
			// the stationary phase's height would be without end. Airy's there is finite and falls as (k0 back)^(-1/3), slower
			// than the rest's (k0 back)^(-1/2): the arms stand out the more the farther back.
			const float airy = std::clamp(std::cbrt(1.f / (std::max)(k0 * back, 1e-3f)), 0.05f, 1.f);
			const float ratio = (std::min)(aside / (std::max)(back, 1e-4f), kCusp);
			const float root = std::sqrt((std::max)(1.f - 8.f * ratio * ratio, 0.f));
			// The transverse (the smaller tan, near the track's way) and the diverging (slanting out).
			const std::array<float, 2> tans{ 2.f * ratio / (1.f + root), (1.f + root) / (4.f * (std::max)(ratio, 1e-3f)) };
			for (int s = 0; s < 2; ++s) {
				const float t = tans[s];
				const float sec2 = 1.f + t * t;
				const float sec = std::sqrt(sec2);
				const float k = k0 * sec2;
				out[s].phase = k * (back - aside * t) / sec;
				out[s].back = k / sec;
				out[s].out = -k * t / sec;
				const float bend = sec * (1.f + 2.f * t * t - ratio * t * (5.f + 6.f * t * t));
				out[s].weight = 1.f / std::sqrt((std::max)(std::abs(bend), airy));
			}
			return out;
		}

		// A wave of `wavelength` metres kept of those no shorter than `shortest`: faded out over the half above it.
		float keptOf(const float wavelength, const float shortest) {
			return shortest > 0.f ? smooth(shortest, 1.5f * shortest, wavelength) : 1.f;
		}
	}

	float wakeHeight(const float speed, const float length, const float displaced, const float gain) {
		const float froude = speed / std::sqrt(kG * (std::max)(length, 0.1f));
		const float hump = 0.45f;
		const float made = froude < hump ? (froude / hump) * (froude / hump) : hump / froude;
		return gain * kWakeGain * (std::max)(displaced, 0.f) / ((std::max)(length, 0.1f) * (std::max)(length, 0.1f)) * made;
	}

	void wakeOn(Wake& wake, const float x, const float z, const float seconds, const float speed, const float length, const float displaced,
		const float gain) {
		if (wake.count > 0) {
			const float dx = x - wake.points[0].x, dz = z - wake.points[0].z;
			if (dx * dx + dz * dz > kWakeJump * kWakeJump) {
				wake.count = 0;
			}
		}
		// A place kept every kWakeEvery: the one where it was told last kept as it was, the newest after now.
		if (wake.count < 2 || ageOf(seconds, wake.points[1].time) >= kWakeEvery) {
			for (int i = (std::min)(wake.count, kWakePoints); i > 0; --i) {
				wake.points[i] = wake.points[i - 1];
			}
			wake.count = (std::min)(wake.count + 1, kWakePoints + 1);
		}
		wake.length = (std::max)(length, 0.1f);
		wake.points[0] = { x, z, seconds, (std::max)(speed, 0.f), wakeHeight(speed, length, displaced, gain) };
		while (wake.count > 1 && ageOf(seconds, wake.points[wake.count - 1].time) > kWakeSeconds) {
			--wake.count;
		}
		// The square it all lies in: its track, out to either side as far as its V spreads behind where it was and the
		// waves past the arms die out.
		float farthest = 0.f;
		wake.minX = wake.maxX = x;
		wake.minZ = wake.maxZ = z;
		for (int i = 0; i < wake.count; ++i) {
			const auto& point = wake.points[i];
			farthest = (std::max)(farthest, point.speed * ageOf(seconds, point.time));
			wake.minX = (std::min)(wake.minX, point.x);
			wake.maxX = (std::max)(wake.maxX, point.x);
			wake.minZ = (std::min)(wake.minZ, point.z);
			wake.maxZ = (std::max)(wake.maxZ, point.z);
		}
		const float margin = 0.45f * (farthest + wake.length) + wake.length;
		wake.minX -= margin;
		wake.minZ -= margin;
		wake.maxX += margin;
		wake.maxZ += margin;
	}

	At wakesAt(const Field& field, const float x, const float z, const float seconds, const uint32_t without, const float shortest) {
		At out;
		for (int w = 0; w < field.wakeCount; ++w) {
			const auto& wake = field.wakes[w];
			if (wake.id == 0 || wake.id == without || wake.count < 2 || x < wake.minX || x > wake.maxX || z < wake.minZ || z > wake.maxZ) {
				continue;
			}
			// The place of its track nearest: on which piece of it, how far along that from its newer end.
			float nearest = 1e30f;
			int piece = 0;
			float along = 0.f;
			for (int i = 0; i + 1 < wake.count; ++i) {
				const auto& a = wake.points[i];
				const auto& b = wake.points[i + 1];
				const float dx = b.x - a.x, dz = b.z - a.z;
				const float long2 = dx * dx + dz * dz;
				const float f = long2 > 1e-8f ? std::clamp(((x - a.x) * dx + (z - a.z) * dz) / long2, 0.f, 1.f) : 0.f;
				const float px = a.x + dx * f - x, pz = a.z + dz * f - z;
				const float d2 = px * px + pz * pz;
				if (d2 < nearest) {
					nearest = d2;
					piece = i;
					along = f;
				}
			}
			const auto& a = wake.points[piece];
			const auto& b = wake.points[piece + 1];
			float backX = b.x - a.x, backZ = b.z - a.z;
			const float pieceLong = std::sqrt(backX * backX + backZ * backZ);
			if (pieceLong < 1e-4f) {
				continue; // stood still there
			}
			backX /= pieceLong;
			backZ /= pieceLong;
			const float time = a.time - ageOf(a.time, b.time) * along; // a the newer
			const float speed = a.speed + (b.speed - a.speed) * along;
			const float height = a.height + (b.height - a.height) * along;
			if (speed < kSlowest || height < 1e-5f) {
				continue;
			}
			const float age = ageOf(seconds, time);
			// From its track there: back along it and out to the side. Back along it past its ends only ahead of it (its newest
			// place) and behind where it was first (its oldest): nearest a place between two pieces, where it turned, the place
			// is all out to the side of it.
			const float relX = x - (a.x + (b.x - a.x) * along), relZ = z - (a.z + (b.z - a.z) * along);
			float past = relX * backX + relZ * backZ;
			if (!(piece == 0 && along <= 0.f && past < 0.f) && !(piece + 2 == wake.count && along >= 1.f && past > 0.f)) {
				past = 0.f;
			}
			float sideX = relX - backX * past, sideZ = relZ - backZ * past;
			const float aside = std::sqrt(sideX * sideX + sideZ * sideZ);
			if (aside > 1e-5f) {
				sideX /= aside;
				sideZ /= aside;
			}
			else {
				sideX = -backZ;
				sideZ = backX;
			}
			// Its waves stand still with it as it was going there: so far behind its bow as it has gone since at that speed
			// (and the waves left go on as they ran when it stops).
			const float back = speed * age + 0.5f * wake.length + past;
			if (back <= 0.f) {
				continue;
			}
			const float k0 = kG / (speed * speed);
			const float wavelength = 2.f * kPi / k0;
			float envelope = height * std::sqrt(wake.length / (wake.length + back)) * std::exp(-age / kWakeFade)
				* (1.f - smooth(kWakeSeconds - 3.f, kWakeSeconds, age)) * smooth(0.f, 0.5f * wake.length, back) * smooth(kSlowest, 2.f * kSlowest, speed);
			// Past its oldest place, nothing it left; past its arms, dying out over a width that grows with the way back.
			if (piece + 2 == wake.count && along >= 1.f && past > 0.f) {
				envelope *= std::exp(-(past * past) / 4.f);
			}
			if (const float outside = aside - kCusp * back; outside > 0.f) {
				const float width = 0.2f * std::cbrt(wavelength * wavelength * back) + 0.1f;
				envelope *= std::exp(-(outside * outside) / (width * width));
			}
			if (envelope < 1e-5f) {
				continue;
			}
			for (const auto& system : kelvin(back, aside, k0)) {
				const float k = std::sqrt(system.back * system.back + system.out * system.out);
				const float h = 0.5f * envelope * system.weight * keptOf(2.f * kPi / (std::max)(k, 1e-6f), shortest);
				if (h < 1e-6f) {
					continue;
				}
				out.height += h * std::cos(system.phase);
				const float s = -h * std::sin(system.phase);
				out.slopeX += s * (system.back * backX + system.out * sideX);
				out.slopeZ += s * (system.back * backZ + system.out * sideZ);
			}
		}
		return out;
	}

	Field raised(const float alongX, const float alongZ, const float speed, const float gain) {
		Field field;
		// As WindComponent's direction: 0 toward +z, a quarter turn toward +x.
		const float wind = std::atan2(alongX, alongZ);
		const float bandWidth = std::sqrt(1.f / std::sqrt(kShorter)) - std::sqrt(std::sqrt(kShorter)); // dw / w of a band
		int count = 0;
		for (int b = 0; b < kBands; ++b) {
			auto& band = field.bands[b];
			const float length = kLongest * std::pow(kShorter, static_cast<float>(b));
			band.k = 2.f * kPi / length;
			band.omega = std::sqrt(kG * band.k);
			band.first = count;
			// Each way a little off its place round the circle (a train's own), so no two bands run the very same ways.
			std::array<float, kWays> way{};
			std::array<float, kWays> spread{};
			float sum = 0.f;
			for (int w = 0; w < kWays; ++w) {
				const uint32_t seed = static_cast<uint32_t>(b * kWays + w) * 2u + 1u;
				way[w] = (static_cast<float>(w) + (hashed(seed) - 0.5f) * 0.6f) * 2.f * kPi / static_cast<float>(kWays);
				spread[w] = std::pow(std::cos(0.5f * between(way[w], wind)), 2.f * kSpread);
				sum += spread[w];
			}
			for (int w = 0; w < kWays && count < kTrains; ++w) {
				float share = std::sqrt(spread[w] / (std::max)(sum, 1e-9f));
				if (share <= kLeast) {
					continue;
				}
				const float t = std::clamp((share - kLeast) / kLeast, 0.f, 1.f);
				share *= t * t * (3.f - 2.f * t);
				auto& train = field.trains[count++];
				train.kx = band.k * std::sin(way[w]);
				train.kz = band.k * std::cos(way[w]);
				train.phase = hashed(static_cast<uint32_t>(b * kWays + w) * 2u + 2u) * 2.f * kPi;
				train.share = share;
			}
			band.count = count - band.first;
		}
		field.count = count;

		const float wind2 = speed * speed;
		if (speed < 0.1f || gain <= 0.f) {
			return field;
		}
		for (int s = 0; s < kFetchSteps; ++s) {
			const float fetch = kFirstFetch * std::pow(2.f, static_cast<float>(s));
			const float grown = (std::min)(kG * fetch / wind2, kGrown);
			const float significant = 0.0016f * std::sqrt(grown) * wind2 / kG;
			const float period = 0.286f * std::cbrt(grown) * speed / kG;
			const float peak = 2.f * kPi / (std::max)(period, 1e-3f);
			const float m0 = significant * significant / 16.f;
			for (int b = 0; b < kBands; ++b) {
				const float w = field.bands[b].omega;
				// Pierson-Moskowitz's shape, scaled so that over all lengths it holds m0: 5 m0 wp^4 w^-5 e^(-5/4 (wp/w)^4).
				const float ratio = peak / w;
				const float density = 5.f * m0 * std::pow(ratio, 4.f) / w * std::exp(-1.25f * std::pow(ratio, 4.f));
				field.height[s * kBands + b] = gain * std::sqrt(2.f * density * bandWidth * w);
			}
		}
		return field;
	}

	float amplitude(const Field& field, const int band, const float fetch) {
		if (band < 0 || band >= kBands) {
			return 0.f;
		}
		const float steps = std::clamp(std::log2((std::max)(fetch, 1e-3f) / kFirstFetch), 0.f, static_cast<float>(kFetchSteps - 1));
		const int s0 = (std::min)(static_cast<int>(steps), kFetchSteps - 1);
		const int s1 = (std::min)(s0 + 1, kFetchSteps - 1);
		const float f = steps - static_cast<float>(s0);
		const float under = std::clamp(fetch / kFirstFetch, 0.f, 1.f);
		return (field.height[s0 * kBands + band] * (1.f - f) + field.height[s1 * kBands + band] * f) * under;
	}

	At at(const Field& field, const float x, const float z, const float fetch, const float seconds, const float shortest, const uint32_t without) {
		At out = field.wakeCount > 0 ? wakesAt(field, x, z, seconds, without, shortest) : At{};
		float energy = 0.f;
		float byK = 0.f;
		for (int b = 0; b < kBands; ++b) {
			const auto& band = field.bands[b];
			if (band.k <= 0.f || 2.f * kPi / band.k < shortest) {
				break;
			}
			const float a = amplitude(field, b, fetch);
			if (a < 1e-5f) {
				continue;
			}
			for (int t = band.first; t < band.first + band.count; ++t) {
				const auto& train = field.trains[t];
				const float h = a * train.share;
				// As sfe_waves.glsl sums it, in floats the same way.
				const float phase = train.kx * x + train.kz * z - band.omega * seconds + train.phase;
				const float s = std::sin(phase);
				const float c = std::cos(phase);
				out.height += h * s;
				out.slopeX += h * train.kx * c;
				out.slopeZ += h * train.kz * c;
				// Deep water's orbit at the surface: forward along the way it runs on a crest, back in a trough, up as the
				// surface rises.
				const float orbit = h * band.omega / band.k;
				out.flowX += orbit * train.kx * s;
				out.flowZ += orbit * train.kz * s;
				out.flowY -= h * band.omega * c;
				energy += h * h;
				byK += h * h * band.k;
			}
		}
		out.wavenumber = energy > 0.f ? byK / energy : 0.f;
		return out;
	}

	void Patch::sample(const Field& field, const float x, const float z, const float size, const float step, const float fetch, const float seconds,
		const uint32_t without) {
		mStep = (std::max)(step, 0.01f);
		mSide = (std::max)(2, static_cast<int>(std::ceil(size / mStep)) + 1);
		mX0 = x - 0.5f * mStep * static_cast<float>(mSide - 1);
		mZ0 = z - 0.5f * mStep * static_cast<float>(mSide - 1);
		mPoints.assign(static_cast<size_t>(mSide) * static_cast<size_t>(mSide), At{});
		float energy = 0.f;
		float byK = 0.f;
		for (int b = 0; b < kBands; ++b) {
			const auto& band = field.bands[b];
			if (band.k <= 0.f || 2.f * kPi / band.k < shortest()) {
				break;
			}
			const float a = amplitude(field, b, fetch);
			if (a < 1e-5f) {
				continue;
			}
			for (int t = band.first; t < band.first + band.count; ++t) {
				const auto& train = field.trains[t];
				const float h = a * train.share;
				const float orbit = h * band.omega / band.k;
				energy += h * h;
				byK += h * h * band.k;
				// Along the grid a train's phase goes up by the same step each point: its sine and cosine turned on by that
				// step's, instead of worked out at each.
				const float stepI = train.kx * mStep;
				const float stepJ = train.kz * mStep;
				const float turnIC = std::cos(stepI), turnIS = std::sin(stepI);
				const float turnJC = std::cos(stepJ), turnJS = std::sin(stepJ);
				const float base = train.kx * mX0 + train.kz * mZ0 - band.omega * seconds + train.phase;
				float rowC = std::cos(base), rowS = std::sin(base);
				for (int j = 0; j < mSide; ++j) {
					float c = rowC, s = rowS;
					At* point = &mPoints[static_cast<size_t>(j) * mSide];
					for (int i = 0; i < mSide; ++i, ++point) {
						point->height += h * s;
						point->slopeX += h * train.kx * c;
						point->slopeZ += h * train.kz * c;
						point->flowX += orbit * train.kx * s;
						point->flowZ += orbit * train.kz * s;
						point->flowY -= h * band.omega * c;
						const float nextC = c * turnIC - s * turnIS;
						s = s * turnIC + c * turnIS;
						c = nextC;
					}
					const float nextC = rowC * turnJC - rowS * turnJS;
					rowS = rowS * turnJC + rowC * turnJS;
					rowC = nextC;
				}
			}
		}
		mWavenumber = energy > 0.f ? byK / energy : 0.f;
		for (auto& point : mPoints) {
			point.wavenumber = mWavenumber;
		}
		// The wakes over it, others' (each point on its own: their waves are no trains).
		bool wakes = false;
		const float half = 0.5f * mStep * static_cast<float>(mSide - 1);
		for (int w = 0; w < field.wakeCount; ++w) {
			const auto& wake = field.wakes[w];
			wakes = wakes || (wake.id != 0 && wake.id != without && wake.count > 1 && x + half >= wake.minX && x - half <= wake.maxX
				&& z + half >= wake.minZ && z - half <= wake.maxZ);
		}
		if (wakes) {
			for (int j = 0; j < mSide; ++j) {
				for (int i = 0; i < mSide; ++i) {
					auto& point = mPoints[static_cast<size_t>(j) * mSide + i];
					const auto wake = wakesAt(field, mX0 + mStep * static_cast<float>(i), mZ0 + mStep * static_cast<float>(j), seconds, without, shortest());
					point.height += wake.height;
					point.slopeX += wake.slopeX;
					point.slopeZ += wake.slopeZ;
				}
			}
		}
	}

	At Patch::at(const float x, const float z) const {
		if (mSide == 0) {
			return {};
		}
		const float u = std::clamp((x - mX0) / mStep, 0.f, static_cast<float>(mSide - 1));
		const float v = std::clamp((z - mZ0) / mStep, 0.f, static_cast<float>(mSide - 1));
		const int i = (std::min)(static_cast<int>(u), mSide - 2);
		const int j = (std::min)(static_cast<int>(v), mSide - 2);
		const float fu = u - static_cast<float>(i);
		const float fv = v - static_cast<float>(j);
		const auto& a = mPoints[static_cast<size_t>(j) * mSide + i];
		const auto& b = mPoints[static_cast<size_t>(j) * mSide + i + 1];
		const auto& c = mPoints[static_cast<size_t>(j + 1) * mSide + i];
		const auto& d = mPoints[static_cast<size_t>(j + 1) * mSide + i + 1];
		const auto mix = [&](const float At::*field) {
			return (a.*field * (1.f - fu) + b.*field * fu) * (1.f - fv) + (c.*field * (1.f - fu) + d.*field * fu) * fv;
		};
		At out;
		out.height = mix(&At::height);
		out.slopeX = mix(&At::slopeX);
		out.slopeZ = mix(&At::slopeZ);
		out.flowX = mix(&At::flowX);
		out.flowY = mix(&At::flowY);
		out.flowZ = mix(&At::flowZ);
		out.wavenumber = mWavenumber;
		return out;
	}

	float windSpeed(const float strength) {
		static float& atFull = SFE::Params::value("Water", "wind speed", 12.f, { .help = "Metres a second of wind at a wind's "
			"full strength (WindComponent's 1, a strong breeze): what raises the waves.", .min = 0.f, .max = 30.f });
		return (std::max)(strength, 0.f) * atFull;
	}

	void raise(const float alongX, const float alongZ, const float strength) {
		static float& gain = SFE::Params::value("Water", "wave height", 1.f, { .help = "The waves the wind raises, times "
			"the heights measured on lakes and seas of their fetch (0 still water).", .min = 0.f, .max = 4.f });
		auto field = raised(alongX, alongZ, windSpeed(strength), gain);
		const float seconds = clock();
		std::lock_guard lock(gMutex);
		// The wakes as they were told, but those not told for as long as one lasts.
		for (int w = 0; w < gNow.wakeCount; ++w) {
			const auto& wake = gNow.wakes[w];
			if (wake.count > 0 && ageOf(seconds, wake.points[0].time) <= kWakeSeconds) {
				field.wakes[field.wakeCount++] = wake;
			}
		}
		gNow = field;
		gRaised.fetch_add(1, std::memory_order_release);
	}

	void wake(const uint32_t id, const float x, const float z, const float speed, const float length, const float displaced) {
		static float& gain = SFE::Params::value("Water", "wake height", 1.f, { .help = "The waves what goes through the water "
			"leaves behind it (a boat's Kelvin wake), times the code's height for its displacement and speed (0 none).", .min = 0.f, .max = 4.f });
		if (id == 0) {
			return;
		}
		const float seconds = clock();
		std::lock_guard lock(gMutex);
		Wake* slot = nullptr;
		for (int w = 0; w < gNow.wakeCount && !slot; ++w) {
			slot = gNow.wakes[w].id == id ? &gNow.wakes[w] : nullptr;
		}
		if (!slot && gNow.wakeCount < kWakes) {
			slot = &gNow.wakes[gNow.wakeCount++];
			*slot = Wake{};
		}
		if (!slot) {
			// All taken: the one told longest ago gives way.
			slot = &gNow.wakes[0];
			for (int w = 1; w < gNow.wakeCount; ++w) {
				if (ageOf(seconds, gNow.wakes[w].points[0].time) > ageOf(seconds, slot->points[0].time)) {
					slot = &gNow.wakes[w];
				}
			}
			*slot = Wake{};
		}
		slot->id = id;
		wakeOn(*slot, x, z, seconds, speed, length, displaced, gain);
		gRaised.fetch_add(1, std::memory_order_release);
	}

	const Field& now() {
		// Each thread's own copy, taken again only when they were raised anew: asked for each floating thing, each step.
		thread_local Field copy;
		thread_local uint64_t seen = ~uint64_t{ 0 };
		const uint64_t raised = gRaised.load(std::memory_order_acquire);
		if (raised != seen) {
			std::lock_guard lock(gMutex);
			copy = gNow;
			seen = raised;
		}
		return copy;
	}

	float clock() {
		// Asked of an engine that is there: instance() would make one.
		return SFE::Singleton<SFE::Engine>::isAlive() ? static_cast<float>(std::fmod(SFE::Engine::instance()->animationClock(), 3600.0)) : 0.f;
	}
}

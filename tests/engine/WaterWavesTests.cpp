#include <gtest/gtest.h>

#include <cmath>
#include <cstdio>
#include <vector>

#include "renderModule/WaterWaves.h"

// The wind's waves (WaterWaves.h), the same for the water drawn and for what floats on it: as high and as long as the
// measurements of fetch-limited seas have them, running with the wind, not moved by its turning, the water going round
// under them as they pass.
namespace SFE::EngineTests {
	namespace {
		namespace Waves = Render::WaterWaves;
		constexpr float kG = 9.81f;

		// The heights over a square of `size` metres a side, every `step`, at `seconds`.
		std::vector<float> heightsOver(const Waves::Field& field, const float fetch, const float size = 60.f, const float step = 0.37f, const float seconds = 0.f) {
			std::vector<float> out;
			for (float z = 0.f; z < size; z += step) {
				for (float x = 0.f; x < size; x += step) {
					out.push_back(Waves::at(field, x, z, fetch, seconds).height);
				}
			}
			return out;
		}

		// Four times the root mean square of the surface's height: its significant height.
		float significant(const std::vector<float>& heights) {
			double square = 0.0;
			for (const float h : heights) {
				square += static_cast<double>(h) * h;
			}
			return 4.f * static_cast<float>(std::sqrt(square / static_cast<double>(heights.size())));
		}

		// JONSWAP's significant height for a wind of `speed` over `fetch`.
		float measured(const float speed, const float fetch) {
			return 0.0016f * speed * std::sqrt(fetch / kG);
		}
	}

	// A strong breeze over a lake: as high as JONSWAP has it -- 12 m/s over 500 m, 14 cm -- within the share of it in waves
	// shorter than the shortest band (the water's drawing adds those as ripples); its longest waves come at the period it
	// has, 1.13 s, about two metres long.
	TEST(WaterWaves, ALakesWavesAreAsHighAndAsLongAsMeasured) {
		const auto field = Waves::raised(0.f, 1.f, 12.f);
		const float height = significant(heightsOver(field, 500.f));
		int strongest = 0;
		for (int b = 0; b < Waves::kBands; ++b) {
			strongest = Waves::amplitude(field, b, 500.f) > Waves::amplitude(field, strongest, 500.f) ? b : strongest;
		}
		const float period = 2.f * 3.14159265f / field.bands[strongest].omega;
		std::printf("12 m/s over 500 m: %.1f cm significant (measured %.1f), the strongest band %.2f m long, %.2f s\n", height * 100.f,
			measured(12.f, 500.f) * 100.f, 2.f * 3.14159265f / field.bands[strongest].k, period);
		EXPECT_NEAR(height, measured(12.f, 500.f), 0.12f * measured(12.f, 500.f));
		EXPECT_NEAR(period, 1.13f, 0.18f);
	}

	// The longer the fetch the higher; a pond's few metres are ripples of a centimetre or less; still air raises none.
	TEST(WaterWaves, TheyGrowWithTheFetchAndTheWind) {
		const auto field = Waves::raised(0.f, 1.f, 12.f);
		float before = 0.f;
		for (const float fetch : { 20.f, 80.f, 300.f, 1200.f }) {
			const float height = significant(heightsOver(field, fetch, 30.f, 0.31f));
			std::printf("12 m/s over %4.0f m: %.1f cm\n", fetch, height * 100.f);
			EXPECT_GT(height, before);
			before = height;
		}
		EXPECT_LT(significant(heightsOver(field, 8.f, 20.f, 0.13f)), 0.01f);
		// Over the same fetch as high as the wind is strong (JONSWAP's height goes as the speed).
		const float ratio = significant(heightsOver(field, 500.f)) / significant(heightsOver(Waves::raised(0.f, 1.f, 8.f), 500.f));
		std::printf("12 m/s against 8 over 500 m: %.2f times as high\n", ratio);
		EXPECT_NEAR(ratio, 1.5f, 0.25f);
		const auto calm = Waves::raised(0.f, 1.f, 0.f);
		for (const float h : heightsOver(calm, 500.f, 10.f, 0.5f)) {
			EXPECT_EQ(h, 0.f);
		}
	}

	// They run with the wind: their trains' way, by their shares, is the wind's, and none runs against it (more than a third
	// of a turn off it; at a quarter, cos^8 of half the angle leaves them a few hundredths of their band's height).
	TEST(WaterWaves, TheyRunWithTheWind) {
		for (const float angle : { 0.f, 1.1f, 2.6f, 4.4f }) {
			const float alongX = std::sin(angle);
			const float alongZ = std::cos(angle);
			const auto field = Waves::raised(alongX, alongZ, 10.f);
			double x = 0.0, z = 0.0;
			float against = 0.f;
			for (int b = 0; b < Waves::kBands; ++b) {
				const auto& band = field.bands[b];
				for (int t = band.first; t < band.first + band.count; ++t) {
					const auto& train = field.trains[t];
					const float share = train.share * train.share;
					x += share * train.kx / band.k;
					z += share * train.kz / band.k;
					if ((train.kx * alongX + train.kz * alongZ) / band.k < -0.5f) {
						against = (std::max)(against, train.share);
					}
				}
			}
			const double length = std::sqrt(x * x + z * z);
			EXPECT_GT((x * alongX + z * alongZ) / length, 0.97) << angle;
			EXPECT_LT(against, 0.05f) << angle;
		}
	}

	// A wind turning a degree changes the surface by a small part of its height wherever it is: its trains run their fixed
	// ways and only grow or fall, so what is there is not moved.
	TEST(WaterWaves, AWindTurningMovesNoWaveThatIsThere) {
		const float turn = 1.f * 3.14159265f / 180.f;
		const auto before = Waves::raised(std::sin(0.4f), std::cos(0.4f), 12.f);
		const auto after = Waves::raised(std::sin(0.4f + turn), std::cos(0.4f + turn), 12.f);
		float most = 0.f;
		for (const float far : { 0.f, 400.f, 900.f }) {
			for (float z = far; z < far + 20.f; z += 0.7f) {
				for (float x = far; x < far + 20.f; x += 0.7f) {
					most = (std::max)(most, std::abs(Waves::at(after, x, z, 500.f, 100.f).height - Waves::at(before, x, z, 500.f, 100.f).height));
				}
			}
		}
		const float height = significant(heightsOver(before, 500.f));
		std::printf("turned a degree: the surface moves %.2f mm at most, of %.1f cm\n", most * 1000.f, height * 100.f);
		EXPECT_LT(most, 0.05f * height);
	}

	// Under the waves the water goes round: up as the surface rises, as fast as it does, forward on a crest and back in a
	// trough -- what the surface rises and falls by is the water moving, and what floats goes with it.
	TEST(WaterWaves, TheWaterGoesRoundUnderThem) {
		const auto field = Waves::raised(0.f, 1.f, 12.f);
		const float dt = 0.002f;
		double ahead = 0.0;
		float worst = 0.f;
		float fastest = 0.f;
		for (int k = 0; k < 400; ++k) {
			const float x = 0.53f * static_cast<float>(k % 20);
			const float z = 0.71f * static_cast<float>(k / 20);
			const auto now = Waves::at(field, x, z, 500.f, 10.f);
			const float rising = (Waves::at(field, x, z, 500.f, 10.f + dt).height - Waves::at(field, x, z, 500.f, 10.f - dt).height) / (2.f * dt);
			worst = (std::max)(worst, std::abs(now.flowY - rising));
			fastest = (std::max)(fastest, std::abs(rising));
			ahead += static_cast<double>(now.height) * now.flowZ;
		}
		std::printf("the water rises as fast as the surface to %.1f mm/s, of %.0f mm/s\n", worst * 1000.f, fastest * 1000.f);
		EXPECT_LT(worst, 0.02f * fastest);
		EXPECT_GT(ahead, 0.0);
	}

	// A patch of the surface reads what the sum gives of the waves it keeps (six of its steps long and longer), between its
	// points to a few millimetres.
	TEST(WaterWaves, APatchReadsTheSurfaceAsTheSumDoes) {
		const auto field = Waves::raised(0.3f, 0.95f, 12.f);
		Waves::Patch patch;
		patch.sample(field, 210.f, -35.f, 8.f, 0.2f, 500.f, 42.f);
		float worst = 0.f;
		float flow = 0.f;
		for (float z = -38.5f; z < -31.5f; z += 0.137f) {
			for (float x = 206.5f; x < 213.5f; x += 0.151f) {
				const auto exact = Waves::at(field, x, z, 500.f, 42.f, patch.shortest());
				const auto read = patch.at(x, z);
				worst = (std::max)(worst, std::abs(read.height - exact.height));
				flow = (std::max)(flow, std::abs(read.flowY - exact.flowY));
			}
		}
		const float kept = significant(heightsOver(field, 500.f, 20.f, 0.29f)) / 4.f;
		std::printf("a patch every 20 cm reads the waves of %.1f m and longer to %.1f mm, of %.1f mm root mean square; the water's rise to %.1f mm/s\n",
			patch.shortest(), worst * 1000.f, kept * 1000.f, flow * 1000.f);
		EXPECT_LT(worst, 0.006f);
		EXPECT_LT(flow, 0.05f);
	}

	namespace {
		// Still water, no wind, and one boat 4 m long displacing half a tonne, told of each 60th of a second as it goes.
		struct Going {
			Waves::Field field = Waves::raised(0.f, 1.f, 0.f);
			float x = 0.f, z = 0.f, seconds = 0.f;
			float length = 4.f;

			Going() {
				field.wakeCount = 1;
				field.wakes[0].id = 7;
			}
			void go(const float alongX, const float alongZ, const float speed, const float time) {
				for (float t = 0.f; t < time; t += 1.f / 60.f) {
					x += alongX * speed / 60.f;
					z += alongZ * speed / 60.f;
					seconds += 1.f / 60.f;
					Waves::wakeOn(field.wakes[0], x, z, seconds, speed, length, 0.5f);
				}
			}
			float heightAt(const float px, const float pz) const { return Waves::wakesAt(field, px, pz, seconds).height; }
			// The highest the wake rises within half its transverse wavelength either way of `back` metres behind the boat
			// going along +z, `aside` out of its track.
			float highestAt(const float back, const float aside, const float speed) const {
				const float half = 3.14159265f * speed * speed / kG;
				float most = 0.f;
				for (float b = back - half; b <= back + half; b += 0.05f) {
					most = (std::max)(most, std::abs(heightAt(x + aside, z - b)));
				}
				return most;
			}
		};
	}

	// A boat going straight leaves Kelvin's wake: its waves along its track as long as they stand still with it going,
	// 2 pi U^2 / g, and the highest out to either side along arms 19.5 degrees off its track.
	TEST(WaterWaves, AWakeIsAVOfNineteenAndAHalfDegrees) {
		Going boat;
		const float speed = 4.f;
		boat.go(0.f, 1.f, speed, 12.f);
		// Crests along the track, from 8 m behind to 30.
		std::vector<float> crests;
		float before = boat.heightAt(boat.x, boat.z - 8.f), here = boat.heightAt(boat.x, boat.z - 8.02f);
		for (float back = 8.04f; back < 30.f; back += 0.02f) {
			const float next = boat.heightAt(boat.x, boat.z - back);
			if (here > before && here > next && here > 0.f) {
				crests.push_back(back - 0.02f);
			}
			before = here;
			here = next;
		}
		ASSERT_GE(crests.size(), 2u);
		const float wavelength = (crests.back() - crests.front()) / static_cast<float>(crests.size() - 1);
		const float expected = 2.f * 3.14159265f * speed * speed / kG;
		// Out to the side at 12 and 24 m behind: where it is highest.
		const auto armAt = [&](const float back) {
			float best = 0.f, at = 0.f;
			for (float aside = 0.f; aside < 0.6f * back; aside += 0.05f) {
				if (const float h = boat.highestAt(back, aside, speed); h > best) {
					best = h;
					at = aside;
				}
			}
			return at;
		};
		const float near = armAt(12.f), far = armAt(24.f);
		const float angle = std::atan((far - near) / 12.f) * 180.f / 3.14159265f;
		std::printf("at 4 m/s its waves along its track %.2f m apart (%.2f m), its arms %.1f and %.1f m out at 12 and 24 m behind: %.1f degrees\n",
			wavelength, expected, near, far, angle);
		EXPECT_NEAR(wavelength, expected, 0.05f * expected);
		EXPECT_NEAR(angle, 19.47f, 2.5f);
		// Past its arms it is still.
		EXPECT_LT(boat.highestAt(18.f, 0.75f * 18.f, speed), 0.1f * boat.highestAt(18.f, near + (far - near) * 0.5f, speed));
	}

	// It falls as it spreads behind; when the boat stops, what it left runs on, lower, and is gone once its places are.
	TEST(WaterWaves, AWakeFallsBehindAndIsGoneInTime) {
		Going boat;
		boat.go(0.f, 1.f, 4.f, 20.f);
		const float nearer = boat.highestAt(6.f, 0.f, 4.f), farther = boat.highestAt(30.f, 0.f, 4.f);
		// The highest anywhere behind it, its arms too.
		const auto highest = [&] {
			float most = 0.f;
			for (float back = 0.f; back < 100.f; back += 0.2f) {
				for (float aside = 0.f; aside < 36.f; aside += 0.3f) {
					most = (std::max)(most, std::abs(boat.heightAt(boat.x + aside, boat.z - back)));
				}
			}
			return most;
		};
		const float going = highest();
		boat.go(0.f, 1.f, 0.f, 10.f);
		const float left = highest();
		boat.go(0.f, 1.f, 0.f, Waves::kWakeSeconds);
		const float gone = highest();
		std::printf("behind it on its track %.0f mm at 6 m, %.0f mm at 30, %.0f mm at most; stopped 10 s, %.0f mm; %.0f s more, %.1f mm\n",
			nearer * 1000.f, farther * 1000.f, going * 1000.f, left * 1000.f, Waves::kWakeSeconds, gone * 1000.f);
		EXPECT_GT(nearer, 0.01f);
		EXPECT_LT(farther, 0.5f * nearer);
		EXPECT_LT(left, 0.6f * going);
		EXPECT_GT(left, 0.f);
		EXPECT_EQ(gone, 0.f);
	}

	// A boat turning leaves its wake along the way it went, not along where it is headed now; and the water rides others'
	// wakes but not its own.
	TEST(WaterWaves, AWakeFollowsTheTrackAndIsLeftOutForWhatLeftIt) {
		Going boat;
		boat.go(0.f, 1.f, 4.f, 6.f);
		boat.go(1.f, 0.f, 4.f, 3.f);
		// 20 m back along the way it came (12 m back along -x to the corner, then 8 m down -z), and 30 m straight behind
		// where it heads now, where a wake laid along its heading would be.
		float along = 0.f, straight = 0.f;
		for (float d = -1.5f; d <= 1.5f; d += 0.05f) {
			along = (std::max)(along, std::abs(boat.heightAt(boat.x - 12.f, boat.z - 8.f + d)));
			straight = (std::max)(straight, std::abs(boat.heightAt(boat.x - 30.f + d, boat.z)));
		}
		std::printf("20 m along its track %.0f mm, 30 m behind where it heads %.2f mm\n", along * 1000.f, straight * 1000.f);
		EXPECT_GT(along, 0.004f);
		EXPECT_LT(straight, 0.1f * along);
		const float px = boat.x - 12.f, pz = boat.z - 8.f;
		EXPECT_NE(Waves::at(boat.field, px, pz, 500.f, boat.seconds).height, 0.f);
		EXPECT_EQ(Waves::at(boat.field, px, pz, 500.f, boat.seconds, 0.f, 7).height, 0.f);
	}
}

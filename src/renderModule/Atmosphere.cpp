#include "Atmosphere.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <execution>
#include <numeric>
#include <vector>

#include "assetsModule/TextureHandler.h"
#include "core/Clocks.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "core/Params.h"
#include "mathModule/MatrixOperations.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE::Render::Atmosphere {
	namespace {
		constexpr double kPlanetRadius = 6371e3;
		constexpr double kAtmosphereRadius = 6471e3;
		constexpr double kRayleigh[3] = { 5.5e-6, 13.0e-6, 22.4e-6 };
		constexpr double kMie = 21e-6;
		constexpr double kRayleighHeight = 8e3;
		constexpr double kMieHeight = 1.2e3;
		constexpr double kMieG = 0.758;
		constexpr double kPi = 3.14159265358979;

		struct D3 {
			double x, y, z;
		};
		D3 add(D3 a, D3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
		D3 mul(D3 a, double s) { return { a.x * s, a.y * s, a.z * s }; }
		double dot(D3 a, D3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
		double length(D3 a) { return std::sqrt(dot(a, a)); }
		D3 normalized(D3 a) {
			const double l = length(a);
			return l > 1e-12 ? mul(a, 1.0 / l) : D3{ 0.0, 1.0, 0.0 };
		}

		double sphereExit(D3 origin, D3 dir, double radius) {
			const double b = dot(origin, dir);
			const double c = dot(origin, origin) - radius * radius;
			return -b + std::sqrt((std::max)(b * b - c, 0.0));
		}

		// Optical depths from p to the top of the atmosphere towards dir.
		void depthsTowards(D3 p, D3 dir, int steps, double& rayleigh, double& mie) {
			const double len = sphereExit(p, dir, kAtmosphereRadius) / steps;
			rayleigh = 0.0;
			mie = 0.0;
			for (int j = 0; j < steps; ++j) {
				const D3 q = add(p, mul(dir, len * (j + 0.5)));
				const double h = (std::max)(length(q) - kPlanetRadius, 0.0);
				rayleigh += std::exp(-h / kRayleighHeight) * len;
				mie += std::exp(-h / kMieHeight) * len;
			}
		}

		constexpr D3 kOrigin{ 0.0, kPlanetRadius + 2.0, 0.0 };

		float& paintedSky() {
			static float& value = Params::value("Graphics", "painted sky", 0.f, { .help = "The sky painted instead of "
				"scattered (sfeCartoonSky: two colours and a clean sweep between them, a few round heaps of cloud), and so "
				"what the water reflects of it: at 0.5 and over.",
				.min = 0.f, .max = 1.f });
			return value;
		}
	}

	namespace {
		// The painted sky's look, each number a Params number of the group "Painted sky", into SkyParams::paint as
		// SFE_SKY_PARAMS lays it out. Their defaults are the look sfeCartoonSky had before they were numbers.
		void paint(float out[23][4]) {
			struct Number {
				int vec;
				int slot;
				const char* name;
				float value;
				float least;
				float most;
				const char* help;
			};
			static const Number kNumbers[] = {
				{ 0, 0, "zenith r", 0.32f, 0.f, 2.f, "The blue painted overhead by day, red." },
				{ 0, 1, "zenith g", 0.56f, 0.f, 2.f, "The blue painted overhead by day, green." },
				{ 0, 2, "zenith b", 1.f, 0.f, 2.f, "The blue painted overhead by day, blue." },
				{ 0, 3, "zenith share", 0.7f, 0.f, 1.f, "How much of the real zenith the painted blue takes the place of." },
				{ 1, 0, "horizon r", 0.66f, 0.f, 2.f, "The pale blue painted along the horizon by day, red." },
				{ 1, 1, "horizon g", 0.8f, 0.f, 2.f, "The pale blue painted along the horizon by day, green." },
				{ 1, 2, "horizon b", 1.f, 0.f, 2.f, "The pale blue painted along the horizon by day, blue." },
				{ 1, 3, "horizon share", 0.7f, 0.f, 1.f, "How much of the real horizon the painted one takes the place of, away from the sun." },
				{ 2, 0, "night zenith r", 0.18f, 0.f, 2.f, "The blue painted overhead at night, red." },
				{ 2, 1, "night zenith g", 0.26f, 0.f, 2.f, "The blue painted overhead at night, green." },
				{ 2, 2, "night zenith b", 0.62f, 0.f, 2.f, "The blue painted overhead at night, blue." },
				{ 2, 3, "zenith gain", 1.9f, 0.f, 6.f, "How bright the painted zenith is against the real one's brightness." },
				{ 3, 0, "night horizon r", 0.3f, 0.f, 2.f, "The horizon painted at night, red." },
				{ 3, 1, "night horizon g", 0.36f, 0.f, 2.f, "The horizon painted at night, green." },
				{ 3, 2, "night horizon b", 0.62f, 0.f, 2.f, "The horizon painted at night, blue." },
				{ 3, 3, "horizon gain", 1.35f, 0.f, 6.f, "How bright the painted horizon is against the real one's brightness." },
				{ 4, 0, "sun disk", 2.07f, 0.2f, 8.f, "Degrees from the painted sun's middle to where its edge begins to soften." },
				{ 4, 1, "sun glow", 0.3f, 0.f, 4.f, "How bright the tight glow round the painted sun is." },
				{ 4, 2, "sun haze", 0.08f, 0.f, 2.f, "How bright the wide glow round the painted sun is." },
				{ 4, 3, "stars", 0.08f, 0.f, 1.f, "How bright the stars are." },
				{ 5, 0, "cloud lit", 2.1f, 0.f, 6.f, "How bright the lit side of a cloud is against the sky's grey round it." },
				{ 5, 1, "cloud shade", 1.2f, 0.f, 4.f, "How bright the shaded side of a cloud is against the sky round it." },
				{ 5, 2, "veils", 1.f, 0.f, 3.f, "How thick the two flat veils of cloud are, against what they were made as." },
				{ 5, 3, "sweep height", 0.6f, 0.05f, 1.f, "How high up the sky the sweep from the horizon's colour to the zenith's reaches (its sine)." },
				{ 6, 0, "cloud r", 1.f, 0.f, 2.f, "The white of a cloud's lit side, red." },
				{ 6, 1, "cloud g", 0.97f, 0.f, 2.f, "The white of a cloud's lit side, green." },
				{ 6, 2, "cloud b", 0.92f, 0.f, 2.f, "The white of a cloud's lit side, blue." },
				{ 6, 3, "shade violet", 1.f, 0.f, 4.f, "How far towards violet a cloud's shaded side goes, against what it was made as." },
				{ 7, 0, "billow bite", 0.74f, 0.f, 1.f, "How deep the billows eat into a heap of cloud: 0 a smooth round heap, 1 a cauliflower." },
				{ 7, 1, "billow size", 3400.f, 500.f, 20000.f, "Metres the billows' solid covers, the coarser of its two sizes." },
				{ 7, 2, "fine billows", 0.42f, 0.f, 1.f, "How much the finer billows, a fifth of the size, count for near the eye." },
				{ 7, 3, "shading", 0.35f, 0.f, 1.f, "How much of a heap's own shading is left in its painted bands: 0 flat bands, 1 none." },
				{ 8, 0, "outline from", 0.14f, 0.f, 1.f, "How hidden the sky behind a heap must be for its outline to begin." },
				{ 8, 1, "outline to", 0.5f, 0.f, 1.f, "How hidden the sky behind a heap must be for its outline to be whole." },
				{ 8, 2, "veil edge", 0.66f, 0.f, 1.f, "The layer's value at which a veil of cloud begins." },
				{ 8, 3, "veil soft", 0.29f, 0.01f, 1.f, "How far past its beginning a veil is whole: small for a crisp edge." },
				{ 9, 0, "veil grey", 0.35f, 0.f, 1.f, "How far the high veil goes from a cloud's lit white towards the sky's grey." },
				{ 9, 1, "veil lit", 0.72f, 0.f, 1.f, "How far the lower veil goes from a cloud's shade towards its lit white." },
				{ 9, 2, "heap tile", 13000.f, 2000.f, 60000.f, "Metres the heaps' layer repeats over: the heaps the larger, and further apart, the more." },
				{ 9, 3, "heap height", 1300.f, 200.f, 4000.f, "Metres from a heap's flat base to the top of the highest." },
				{ 10, 0, "deck from", 0.6f, 0.f, 1.f, "The cloud cover at which the heaps begin to run together into one grey deck over the sky." },
				{ 10, 1, "deck to", 0.9f, 0.f, 1.f, "The cloud cover at which the deck covers the whole sky." },
				{ 10, 2, "deck bright", 0.95f, 0.f, 2.f, "How bright the deck is against the grey of the sky it covers." },
				{ 10, 3, "storm dark", 0.6f, 0.f, 1.f, "How bright the deck is still, of that, at full cover: a storm's." },
				{ 11, 0, "heaps from", 1.f, 0.f, 1.f, "How high up the sky (its sine) the heaps begin to thin out: higher only the veils, as a painter leaves the heaps along the horizon. 1 none thin out." },
				{ 11, 1, "heaps gone", 1.f, 0.f, 1.f, "How high up the sky (its sine) the heaps are gone." },
				{ 11, 2, "veil stretch", 1.f, 0.2f, 6.f, "How long the veils' streaks are drawn out along their way, against what they were made as." },
				{ 11, 3, "deck lumps", 0.15f, 0.f, 0.5f, "How much lighter and darker the deck's broad soft areas are." },
				{ 12, 0, "star size", 0.07f, 0.01f, 0.5f, "Degrees across a star's dot." },
				{ 12, 1, "star glow", 0.f, 0.f, 2.f, "How bright the faint glow round the brighter stars is." },
				{ 12, 2, "twinkle", 0.f, 0.f, 1.f, "How much of its light a star loses at the bottom of its twinkle." },
				{ 12, 3, "twinkle pace", 1.f, 0.f, 8.f, "About how many times a second a star twinkles; each its own pace about it." },
				{ 13, 0, "shooting stars", 0.f, 0.f, 30.f, "How many shooting stars cross the night sky a minute, on the whole." },
				{ 13, 1, "shooting star span", 12.f, 1.f, 60.f, "Degrees a shooting star crosses." },
				{ 13, 2, "comets", 0.f, 0.f, 120.f, "How many comets cross the night sky an hour, on the whole." },
				{ 13, 3, "comet span", 30.f, 1.f, 120.f, "Degrees a comet crosses." },
				{ 14, 0, "shape stretch", 1.f, 0.2f, 6.f, "How many times longer along the wind than across the drawn clouds are: rows of them." },
				{ 14, 1, "wisps", 0.f, 0.f, 1.f, "How much of a wispy tail a drawn cloud trails where it thins." },
				{ 14, 2, "wisp stretch", 2.f, 0.2f, 8.f, "How many times further along the wind the wisps are drawn out than the clouds." },
				{ 14, 3, "shape warp", 0.f, 0.f, 2.f, "How far the drawn clouds' shapes are bent, so their rows are not straight." },
				{ 15, 0, "lit rim", 0.25f, 0.f, 2.f, "How far in from the side towards the top of the sky a drawn cloud is lit, of a billow's size." },
				{ 15, 1, "underside", 0.3f, 0.f, 1.f, "How much darker than its shade a drawn cloud's underside is." },
				{ 15, 2, "layer height", 2200.f, 300.f, 9000.f, "Metres up the drawn clouds' layer is." },
				{ 15, 3, "drawn clouds", 0.f, 0.f, 1.f, "1 the clouds drawn as one layer of flat shapes, as the painted references are; 0 heaps a ray marches through." },
				{ 16, 0, "bump flat", 0.35f, 0.05f, 1.f, "How far below its middle a drawn cloud's bump reaches, of how far above: a flat underside." },
				{ 16, 1, "bump lift", 0.12f, 0.f, 1.f, "How far past the mass's edge a drawn cloud's bumps still grow: domes standing out of it." },
				{ 16, 2, "bump spread", 0.45f, 0.f, 0.9f, "How much bigger or smaller than the next a drawn cloud's bump is." },
				{ 16, 3, "small bumps", 0.35f, 0.1f, 0.9f, "The size of the small bumps on a drawn cloud's edge, of the big ones' (billow size)." },
				{ 17, 0, "layers", 1.f, 1.f, 3.f, "How many layers of drawn clouds there are, one over the other." },
				{ 17, 1, "layer step", 1.7f, 1.f, 4.f, "How many times higher each further layer of drawn clouds is than the one before." },
				{ 17, 2, "back opacity", 0.5f, 0.f, 1.f, "How solid the farthest layer of drawn clouds is, the nearest whole." },
				{ 17, 3, "back blue", 0.45f, 0.f, 1.f, "How far the farthest layer of drawn clouds goes to the sky's own colour behind it." },
				{ 18, 0, "front soft", 1.6f, 0.5f, 20.f, "Pixels the nearest drawn clouds' edge goes soft over." },
				{ 18, 1, "back soft", 6.f, 0.5f, 40.f, "Pixels the farthest drawn clouds' edge goes soft over." },
				{ 18, 2, "see through", 0.25f, 0.f, 1.f, "How much of the sky shows through a drawn cloud where it thins towards its edge." },
				{ 18, 3, "back cover", 0.25f, 0.f, 0.5f, "How much less of the sky each further layer of drawn clouds covers." },
				{ 19, 0, "painted clouds", 0.f, 0.f, 1.f, "1 the clouds painted pictures (scripts/cloud_sprites.py) standing on their layers, over drawn or heaped ones." },
				{ 19, 1, "cloud size", 5000.f, 500.f, 30000.f, "Metres across a painted cloud's picture, give or take a third." },
				{ 19, 2, "cloud spacing", 7000.f, 500.f, 40000.f, "Metres of its layer each painted cloud has to itself at most." },
				{ 19, 3, "cloud amount", 1.f, 0.f, 3.f, "How many of the cells of their layer have a painted cloud, against twice the cover." },
				{ 20, 0, "near height", 1800.f, 200.f, 9000.f, "Metres up the near painted clouds stand." },
				{ 20, 1, "far height", 3600.f, 200.f, 15000.f, "Metres up the far painted clouds stand." },
				{ 20, 2, "far size", 1.4f, 0.3f, 4.f, "How many times bigger and further apart the far painted clouds are than the near." },
				{ 20, 3, "far amount", 0.8f, 0.f, 3.f, "How many far painted clouds there are against the near ones." },
				{ 21, 0, "deck shade", 1.f, 0.f, 2.f, "How bright a cloud's shaded side is under the deck, against the deck's grey: below 1 dark clouds under a lighter sky." },
				{ 21, 1, "deck lit", 1.f, 0.f, 2.f, "How bright a cloud's lit side is under the deck, against the deck's grey." },
				{ 21, 2, "deck slate", 0.f, 0.f, 1.f, "How far a cloud's shaded side under the deck goes from grey towards a cold slate blue." },
				{ 22, 0, "cover growth", 1.f, 1.f, 6.f, "How many times bigger the painted clouds grow as they close into the deck: what covers the sky is they, run together." },
				{ 22, 2, "deck height", 2600.f, 300.f, 9000.f, "Metres up the ceiling of the deck is, seen from under as it closes: under the far painted clouds, over the near ones." },
				{ 22, 3, "deck tile", 12000.f, 2000.f, 60000.f, "Metres the deck's painted ceiling repeats over: its masses the bigger the more." },
				{ 22, 1, "grey behind", 1.f, 0.f, 1.f, "How far the sky behind the clouds goes to the deck's grey under a full deck, the sun and the stars hidden with it: seen only where the clouds still part." },
			};
			static std::vector<float*> values;
			if (values.empty()) {
				for (const auto& n : kNumbers) {
					values.push_back(&Params::value("Painted sky", n.name, n.value, { .help = n.help, .min = n.least, .max = n.most }));
				}
			}
			for (size_t i = 0; i < std::size(kNumbers); ++i) {
				out[kNumbers[i].vec][kNumbers[i].slot] = *values[i];
			}
		}
	}

	Math::Vec3 radiance(const Math::Vec3& viewDir, const Math::Vec3& sun) {
		constexpr int steps = 10;
		constexpr int lightSteps = 4;
		const D3 toSun = normalized({ sun.x, sun.y, sun.z });
		const D3 dir = normalized({ viewDir.x, (std::max)(viewDir.y, 0.f), viewDir.z });
		const double stepLen = sphereExit(kOrigin, dir, kAtmosphereRadius) / steps;

		double rayleigh[3]{};
		double mie[3]{};
		double depthR = 0.0;
		double depthM = 0.0;
		for (int i = 0; i < steps; ++i) {
			const D3 p = add(kOrigin, mul(dir, stepLen * (i + 0.5)));
			const double h = length(p) - kPlanetRadius;
			const double dR = std::exp(-h / kRayleighHeight) * stepLen;
			const double dM = std::exp(-h / kMieHeight) * stepLen;
			depthR += dR;
			depthM += dM;
			double lightR = 0.0;
			double lightM = 0.0;
			depthsTowards(p, toSun, lightSteps, lightR, lightM);
			for (int c = 0; c < 3; ++c) {
				const double attenuation = std::exp(-(kMie * (depthM + lightM) + kRayleigh[c] * (depthR + lightR)));
				rayleigh[c] += dR * attenuation;
				mie[c] += dM * attenuation;
			}
		}

		const double mu = dot(dir, toSun);
		const double g2 = kMieG * kMieG;
		const double phaseR = 3.0 / (16.0 * kPi) * (1.0 + mu * mu);
		const double phaseM = 3.0 / (8.0 * kPi) * ((1.0 - g2) * (1.0 + mu * mu))
			/ (std::pow(1.0 + g2 - 2.0 * mu * kMieG, 1.5) * (2.0 + g2));
		const auto channel = [&](int c) { return static_cast<float>(rayleigh[c] * phaseR * kRayleigh[c] + mie[c] * phaseM * kMie); };
		// The moon lights the night sky the way the sun lights the day one, only far fainter and colder: without it
		// the sky goes to nothing once the sun is down, and everything it lights goes black with it.
		const double night = std::clamp((0.06 - sun.y) / 0.16, 0.0, 1.0);
		const Math::Vec3 moonlit{ 0.55f, 0.72f, 1.f };
		const float up = std::clamp(static_cast<float>(dir.y), 0.f, 1.f);
		const float glow = kMoonlight * static_cast<float>(night * night) * (0.55f + 0.45f * (1.f - up));
		return { channel(0) + moonlit.x * glow, channel(1) + moonlit.y * glow, channel(2) + moonlit.z * glow };
	}

	Math::Vec3 sunTransmittance(const Math::Vec3& sun) {
		// Just above the horizon at worst: below it the terrain would shadow everything anyway.
		const D3 toSun = normalized({ sun.x, (std::max)(sun.y, 0.02f), sun.z });
		double depthR = 0.0;
		double depthM = 0.0;
		depthsTowards(kOrigin, toSun, 32, depthR, depthM);
		// Once the sun is under the horizon, its light fades out over the twilight instead of shining through the ground.
		const double set = std::clamp((sun.y + 0.1) / 0.13, 0.0, 1.0);
		const double twilight = set * set * (3.0 - 2.0 * set);
		const auto channel = [&](int c) { return static_cast<float>(std::exp(-(kRayleigh[c] * depthR + kMie * depthM)) * twilight); };
		return { channel(0), channel(1), channel(2) };
	}

	std::optional<ComponentsModule::SkyComponent> sceneSky(const bool withSettings) {
		for (const auto& [id, sky] : ECSHandler::registry().view<const ComponentsModule::SkyComponent>()) {
			if (!sky) {
				continue;
			}
			auto result = *sky;
			auto* renderSystem = withSettings ? ECSHandler::getSystem<SystemsModule::RenderSystem>() : nullptr;
			if (renderSystem && renderSystem->getRenderData().graphics.timeOfDay >= 0.f) {
				result.setTimeOfDay(renderSystem->getRenderData().graphics.timeOfDay);
			}
			return result;
		}
		return std::nullopt;
	}

	std::optional<ComponentsModule::WindComponent> sceneWind(const bool withSettings) {
		for (const auto& [id, wind] : ECSHandler::registry().view<const ComponentsModule::WindComponent>()) {
			if (!wind) {
				continue;
			}
			auto result = *wind;
			auto* renderSystem = withSettings ? ECSHandler::getSystem<SystemsModule::RenderSystem>() : nullptr;
			if (renderSystem && renderSystem->getRenderData().graphics.windStrength >= 0.f) {
				result.strength = renderSystem->getRenderData().graphics.windStrength;
			}
			return result;
		}
		return std::nullopt;
	}

	bool skyParams(const SystemsModule::RenderData& renderData, SkyParams& out) {
		const auto sky = sceneSky();
		if (!sky) {
			return false;
		}
		const auto toSun = sky->toSun();
		const auto sun = sunTransmittance(toSun) * renderData.graphics.sunIntensity * sky->sunThrough;
		out.invViewProj = Math::inverse(renderData.current.PV); // unjittered on the CPU side
		out.toSun[0] = toSun.x;
		out.toSun[1] = toSun.y;
		out.toSun[2] = toSun.z;
		out.toSun[3] = sky->cloudCoverage;
		out.sunColor[0] = sun.x;
		out.sunColor[1] = sun.y;
		out.sunColor[2] = sun.z;
		// Wrapped so the float keeps its precision in a long session; the drift jumps once a day.
		out.sunColor[3] = static_cast<float>(std::fmod(Engine::instance()->animationClock(), 3600.0)); // as RenderSystem wraps the wind clock: the cloud drift must match between the sky and the shadows it casts
		out.cameraPos[0] = renderData.mCameraPos.x;
		out.cameraPos[1] = renderData.mCameraPos.y;
		out.cameraPos[2] = renderData.mCameraPos.z;
		out.cameraPos[3] = kSkyBrightness * renderData.graphics.sunIntensity;
		out.wind[0] = renderData.current.wind.x;
		out.wind[1] = renderData.current.wind.y;
		out.wind[2] = renderData.current.wind.z;
		out.wind[3] = paintedSky();
		paint(out.paint);
		out.paint[21][3] = sky->storm;
		return true;
	}

	SkyTexture cloudTexture() {
		static SkyTexture clouds;
		if (!clouds.texture) {
			if (const auto* texture = AssetsModule::TextureHandler::instance()->loadTexture("textures/sky/clouds.png")) {
				clouds.texture = texture->texture;
				clouds.sampler = texture->sampler;
			}
		}
		return clouds;
	}

	SkyTexture cloudSprites() {
		static SkyTexture sprites;
		if (!sprites.texture) {
			if (const auto* texture = AssetsModule::TextureHandler::instance()->loadTexture("textures/sky/cloud_sprites.png")) {
				sprites.texture = texture->texture;
				sprites.sampler = texture->sampler;
			}
		}
		return sprites;
	}

	SkyTexture cloudDeck() {
		static SkyTexture deck;
		if (!deck.texture) {
			if (const auto* texture = AssetsModule::TextureHandler::instance()->loadTexture("textures/sky/cloud_deck.png")) {
				deck.texture = texture->texture;
				deck.sampler = texture->sampler;
			}
		}
		return deck;
	}

	SkyTexture skyTexture() {
		constexpr uint32_t kWidth = 128;
		constexpr uint32_t kHeight = 32;
		static SkyTexture sky;
		// Three written in turn, each by then read by no frame still in flight: made anew each time (and the old freed),
		// or written over while frames still read it, it held the driver up for seconds at a time.
		static std::array<TextureHandle, 3> ring;
		static size_t written = 0;
		static Math::Vec3 bakedFor{ 0.f, -2.f, 0.f };
		// When it was last baked, on the simulation's clock: a sun on the move is baked again at most every 0.1 s of the
		// world's time, so a frame stepped shows the same sky on every run.
		static double bakedAt = 0.0;

		auto* rhi = Engine::instance()->rhi();
		const double now = Clocks::simulation();
		if (!sky.sampler) {
			SamplerDesc desc;
			desc.addressU = AddressMode::Repeat;
			sky.sampler = rhi->createSampler(desc);
		}

		const auto scene = sceneSky();
		const Math::Vec3 toSun = scene ? scene->toSun() : Math::Vec3{ 0.f, 1.f, 0.f };
		const bool moved = toSun.x != bakedFor.x || toSun.y != bakedFor.y || toSun.z != bakedFor.z;
		if (sky.texture && (!moved || (now >= bakedAt && now - bakedAt < 0.1))) {
			return sky;
		}

		std::vector<float> texels(static_cast<size_t>(kWidth) * kHeight * 4);
		std::vector<uint32_t> rows(kHeight);
		std::iota(rows.begin(), rows.end(), 0u);
		std::for_each(std::execution::par, rows.begin(), rows.end(), [&](const uint32_t row) {
			const float v = (static_cast<float>(row) + 0.5f) / kHeight;
			const float height = v * v;
			const float across = std::sqrt((std::max)(1.f - height * height, 0.f));
			for (uint32_t column = 0; column < kWidth; ++column) {
				const float azimuth = ((static_cast<float>(column) + 0.5f) / kWidth - 0.5f) * 6.2831853f;
				const auto color = radiance({ std::cos(azimuth) * across, height, std::sin(azimuth) * across }, toSun);
				const size_t at = (static_cast<size_t>(row) * kWidth + column) * 4;
				texels[at] = color.x;
				texels[at + 1] = color.y;
				texels[at + 2] = color.z;
				texels[at + 3] = 1.f;
			}
		});
		written = (written + 1) % ring.size();
		if (ring[written]) {
			rhi->updateTexture(ring[written], 0, 0, kWidth, kHeight, TextureFormat::RGBA32F, texels.data());
		}
		else {
			TextureDesc desc;
			desc.width = kWidth;
			desc.height = kHeight;
			desc.format = TextureFormat::RGBA32F;
			ring[written] = rhi->createTexture(desc, texels.data());
		}
		sky.texture = ring[written];
		bakedFor = toSun;
		bakedAt = now;
		return sky;
	}
}

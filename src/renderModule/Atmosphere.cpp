#include "Atmosphere.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <fstream>
#include <numeric>
#include <vector>

#include "assetsModule/TextureHandler.h"
#include "componentsModule/TransformComponent.h"
#include "core/Clocks.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "core/FileSystem.h"
#include "core/Params.h"
#include "core/Pending.h"
#include "mathModule/MatrixOperations.h"
#include "multithreading/Tasks.h"
#include "renderModule/DeviceLife.h"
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
		void paint(float out[13][4]) {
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
				{ 7, 0, "veil edge", 0.66f, 0.f, 1.f, "The layer's value at which a veil of cloud begins." },
				{ 7, 1, "veil soft", 0.29f, 0.01f, 1.f, "How far past its beginning a veil is whole: small for a crisp edge." },
				{ 7, 2, "veil grey", 0.35f, 0.f, 1.f, "How far the high veil goes from a cloud's lit white towards the sky's grey." },
				{ 7, 3, "veil lit", 0.72f, 0.f, 1.f, "How far the lower veil goes from a cloud's shade towards its lit white." },
				{ 8, 0, "deck from", 0.6f, 0.f, 1.f, "The cloud cover at which the heaps begin to run together into one grey deck over the sky." },
				{ 8, 1, "deck to", 0.9f, 0.f, 1.f, "The cloud cover at which the deck covers the whole sky." },
				{ 8, 2, "deck bright", 0.95f, 0.f, 2.f, "How bright the deck is against the grey of the sky it covers." },
				{ 8, 3, "storm dark", 0.6f, 0.f, 1.f, "How bright the deck is still, of that, at full cover: a storm's." },
				{ 9, 0, "veil stretch", 1.f, 0.2f, 6.f, "How long the veils' streaks are drawn out along their way, against what they were made as." },
				{ 9, 1, "deck lumps", 0.15f, 0.f, 0.5f, "How much lighter and darker the deck's broad soft areas are." },
				{ 9, 2, "grey behind", 1.f, 0.f, 1.f, "How far the sky behind the clouds goes to the deck's grey under a full deck, the sun and the stars hidden with it: seen only where the clouds still part." },
				{ 10, 0, "star size", 0.07f, 0.01f, 0.5f, "Degrees across a star's dot." },
				{ 10, 1, "star glow", 0.f, 0.f, 2.f, "How bright the faint glow round the brighter stars is." },
				{ 10, 2, "twinkle", 0.f, 0.f, 1.f, "How much of its light a star loses at the bottom of its twinkle." },
				{ 10, 3, "twinkle pace", 1.f, 0.f, 8.f, "About how many times a second a star twinkles; each its own pace about it." },
				{ 11, 0, "shooting stars", 0.f, 0.f, 30.f, "How many shooting stars cross the night sky a minute, on the whole." },
				{ 11, 1, "shooting star span", 12.f, 1.f, 60.f, "Degrees a shooting star crosses." },
				{ 11, 2, "comets", 0.f, 0.f, 120.f, "How many comets cross the night sky an hour, on the whole." },
				{ 11, 3, "comet span", 30.f, 1.f, 120.f, "Degrees a comet crosses." },
				{ 12, 0, "deck shade", 1.f, 0.f, 2.f, "How bright a cloud's shaded side is under the deck, against the deck's grey: below 1 dark clouds under a lighter sky." },
				{ 12, 1, "deck lit", 1.f, 0.f, 2.f, "How bright a cloud's lit side is under the deck, against the deck's grey." },
				{ 12, 2, "deck slate", 0.f, 0.f, 1.f, "How far a cloud's shaded side under the deck goes from grey towards a cold slate blue." },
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

		// The clouds' layer, shape, light and march (sfe_clouds.glsl), each number a Params number of the group "Clouds",
		// into SkyParams::clouds as SFE_SKY_PARAMS lays it out.
		void clouds(float out[10][4]) {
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
				{ 0, 0, "base", 1500.f, 100.f, 8000.f, "Metres up the clouds' flat bases are." },
				{ 0, 1, "thickness", 1400.f, 100.f, 8000.f, "Metres from a base to the top of the tallest heap in fair weather." },
				{ 0, 2, "storm thickness", 5000.f, 0.f, 12000.f, "Metres a storm's clouds tower higher than that." },
				{ 0, 3, "weather tile", 40000.f, 2000.f, 200000.f, "Metres the map of where the clouds are repeats over: the groups of them the bigger the more." },
				{ 1, 0, "shape tile", 6500.f, 500.f, 40000.f, "Metres the heaps' shapes repeat over: a heap the bigger the more." },
				{ 1, 1, "detail tile", 550.f, 50.f, 8000.f, "Metres the billows that wear a heap's edge repeat over." },
				{ 1, 2, "erosion", 0.45f, 0.f, 1.f, "How deep the billows wear into a heap's edge: 0 smooth, 1 frayed to nothing." },
				{ 1, 3, "density", 0.06f, 0.001f, 0.5f, "How much light a metre of cloud takes away: high for crisp solid heaps, low for soft see-through ones." },
				{ 2, 0, "cover gain", 0.75f, 0.f, 4.f, "How fast the clouds spread over the map as the weather's cover grows." },
				{ 2, 1, "cover sharpness", 3.f, 0.1f, 8.f, "How sharply a column of the map goes from clear to cloud: high for separate heaps, low for a spread of thin ones." },
				{ 2, 2, "overcast kind", 0.35f, 0.f, 1.f, "The kind the clouds go to as they run together into an overcast: 0 a flat low sheet, 1 heaps." },
				{ 2, 3, "distance", 40000.f, 2000.f, 200000.f, "Metres along a ray the clouds are looked for: past that the sky is clear." },
				{ 3, 0, "band from", 0.42f, 0.f, 1.f, "The light at which a cloud's shade steps up to its middle tone." },
				{ 3, 1, "band to", 0.7f, 0.f, 1.f, "The light at which its middle tone steps up to its lit white." },
				{ 3, 2, "smooth share", 0.2f, 0.f, 1.f, "How much of its smooth shading is left over the bands: 0 flat bands, 1 no bands." },
				{ 3, 3, "silver", 0.6f, 0.f, 4.f, "How bright the thin edge of a cloud glows looking towards the sun." },
				{ 4, 0, "ambient top", 0.9f, 0.f, 2.f, "How much light the sky gives a cloud at its top." },
				{ 4, 1, "ambient base", 0.05f, 0.f, 2.f, "How much light the sky gives a cloud at its base." },
				{ 4, 2, "sun light", 0.45f, 0.f, 4.f, "How much light the sun gives a cloud where nothing stands between them." },
				{ 4, 3, "haze", 35000.f, 1000.f, 500000.f, "Metres over which a far cloud fades into the sky behind it: two thirds faded at that distance." },
				{ 5, 0, "layers", 64.f, 8.f, 256.f, "Level sheets the clouds are read on through their layer, base to top, at the least: finer ones between them where a ray crosses them low (slab long)." },
				{ 5, 2, "slab long", 90.f, 2.f, 1000.f, "Metres apart along a ray its reads are, at most, on finer sheets between the layers where it crosses them low: further apart, a cloud's edge comes out in a comb of fine lines, the clouds low over the horizon in flat streaks; closer, the dearer." },
				{ 5, 1, "light reach", 1200.f, 50.f, 8000.f, "Metres towards the sun a cloud's sample looks for what shades it." },
				{ 5, 3, "drift", 1.f, 0.f, 8.f, "How fast the wind carries the clouds, against the drift the sky had." },
				{ 6, 0, "storm dark", 0.5f, 0.f, 1.f, "How much darker a storm's clouds are towards their bases." },
				{ 6, 1, "kind bias", -0.1f, -1.f, 1.f, "Added to the kind the map gives: up for taller heaps, down for flatter." },
				{ 6, 2, "solid", 0.07f, 0.01f, 1.f, "How thick a cloud is where it is whole: low for a crisp painted edge, high for one that thins out over its breadth." },
				{ 6, 3, "fair most", 0.65f, 0.f, 1.f, "The most of a column of the map fair weather covers: below 1 the heaps' own shapes part them." },
				{ 7, 0, "deck most", 0.97f, 0.f, 1.f, "The most of a column a deck covers: below 1 it thins in places." },
				{ 7, 1, "cover curve", 0.6f, 0.1f, 2.f, "How the threshold the map is cut at follows the weather's cover: below 1 a few heaps even in clear weather." },
				{ 7, 2, "light depth", 6.f, 0.f, 40.f, "How much of the sun's light a cloud takes when all the way to it, as far as it is looked for, is cloud: the shading from lit sides to shaded ones." },
				{ 7, 3, "sun tint", 0.7f, 0.f, 1.f, "How far what the sun lights takes its colour: warm at sunset." },
				{ 8, 0, "tall least", 0.45f, 0.f, 1.f, "The least a cloud grows of the tallest of its kind: clouds side by side not all of one height, a deck thicker in places." },
				{ 8, 1, "tall tile", 0.37f, 0.05f, 4.f, "The tile of that pattern against the weather map's." },
				{ 8, 2, "stretch", 3.f, 1.f, 8.f, "How many times longer along the wind than across the clouds are drawn out: rows and streaks of them, as painted skies have." },
				{ 8, 3, "base soft", 2.f, 1.f, 8.f, "How many times softer a cloud's base is than its top: crisp over, melting into the sky under." },
				{ 9, 0, "shade bright", 0.5f, 0.f, 1.f, "How bright a fair cloud's shade is against its lit side, in the sky's own blue (mixed from the white and a dark blue it only went grey); under a deck the deck's own." },
				{ 9, 1, "deck thickness", 1800.f, 0.f, 8000.f, "Metres the layer grows thicker as the clouds run together into a deck: thicker and thinner in places, darker and lighter." },
				{ 9, 3, "slab reads", 8.f, 1.f, 128.f, "The most finer sheets in a layer's slab, however low a ray crosses it: by twos, 2, 4, 8..." },
				{ 9, 2, "over depth", 4.f, 0.f, 20.f, "How dark the sky's light is under a whole layer's height of cloud: a heap's base under its body, a deck darker where it is thick." },
			};
			static std::vector<float*> values;
			if (values.empty()) {
				for (const auto& n : kNumbers) {
					values.push_back(&Params::value("Clouds", n.name, n.value, { .help = n.help, .min = n.least, .max = n.most }));
				}
			}
			for (size_t i = 0; i < std::size(kNumbers); ++i) {
				out[kNumbers[i].vec][kNumbers[i].slot] = *values[i];
			}
		}

		// A volume (scripts/cloud_noise.py: 'SFV1', width, height and depth as uint32, then RGBA8 texels, x fastest, then
		// y, then z), sampled linearly and wrapping on every axis. One texel of nothing if the file is not there or not
		// one: a shader's volume is still bound to a volume.
		SkyTexture loadVolume(const char* path) {
			SkyTexture volume;
			std::ifstream in(FileSystem::resolve(path), std::ios::binary);
			char magic[4]{};
			uint32_t size[3]{};
			std::vector<uint8_t> texels;
			if (in.read(magic, 4) && std::memcmp(magic, "SFV1", 4) == 0 && in.read(reinterpret_cast<char*>(size), sizeof(size))) {
				texels.resize(static_cast<size_t>(size[0]) * size[1] * size[2] * 4u);
				if (!in.read(reinterpret_cast<char*>(texels.data()), static_cast<std::streamsize>(texels.size()))) {
					texels.clear();
				}
			}
			if (texels.empty()) {
				size[0] = size[1] = size[2] = 1u;
				texels.assign(4u, 0u);
			}
			auto* rhi = Engine::instance()->rhi();
			TextureDesc desc;
			desc.width = size[0];
			desc.height = size[1];
			desc.depth = size[2];
			desc.dimension = TextureDimension::Tex3D;
			desc.format = TextureFormat::RGBA8;
			desc.usage = TextureUsage::Sampled;
			desc.debugName = "Atmosphere volume";
			volume.texture = rhi->createTexture(desc, texels.data());
			SamplerDesc sampler;
			sampler.addressU = AddressMode::Repeat;
			sampler.addressV = AddressMode::Repeat;
			sampler.addressW = AddressMode::Repeat;
			volume.sampler = rhi->createSampler(sampler);
			return volume;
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

	namespace {
		std::optional<ComponentsModule::SkyComponent> liveSky() {
			for (const auto& [id, sky] : ECSHandler::registry().view<const ComponentsModule::SkyComponent>()) {
				if (sky) {
					return *sky;
				}
			}
			return std::nullopt;
		}

		std::optional<ComponentsModule::WindComponent> liveWind() {
			for (const auto& [id, wind] : ECSHandler::registry().view<const ComponentsModule::WindComponent>()) {
				if (wind) {
					return *wind;
				}
			}
			return std::nullopt;
		}

		std::optional<SceneWater> liveWater() {
			for (const auto& [id, water, transform] : ECSHandler::registry().view<const ComponentsModule::WaterComponent, const ComponentsModule::TransformComponent>()) {
				if (water && transform) {
					return SceneWater{ *water, transform->getPos(true) };
				}
			}
			return std::nullopt;
		}

		// The sky, the wind and the water as the frame being recorded reads them (takeFrame).
		struct FrameScene {
			std::optional<ComponentsModule::SkyComponent> sky;
			std::optional<ComponentsModule::WindComponent> wind;
			std::optional<SceneWater> water;
			bool taken = false;
		} gFrameScene;

		bool sceneFromFrame() {
			return WorldGuard::tClosed && gFrameScene.taken;
		}
	}

	void takeFrame() {
		gFrameScene = { liveSky(), liveWind(), liveWater(), true };
	}

	std::optional<SceneWater> sceneWater() {
		return sceneFromFrame() ? gFrameScene.water : liveWater();
	}

	std::optional<ComponentsModule::SkyComponent> sceneSky(const bool withSettings) {
		auto result = sceneFromFrame() ? gFrameScene.sky : liveSky();
		auto* renderSystem = result && withSettings ? ECSHandler::getSystem<SystemsModule::RenderSystem>() : nullptr;
		if (renderSystem && renderSystem->getRenderData().graphics.timeOfDay >= 0.f) {
			result->setTimeOfDay(renderSystem->getRenderData().graphics.timeOfDay);
		}
		return result;
	}

	std::optional<ComponentsModule::WindComponent> sceneWind(const bool withSettings) {
		auto result = sceneFromFrame() ? gFrameScene.wind : liveWind();
		auto* renderSystem = result && withSettings ? ECSHandler::getSystem<SystemsModule::RenderSystem>() : nullptr;
		if (renderSystem && renderSystem->getRenderData().graphics.windStrength >= 0.f) {
			result->strength = renderSystem->getRenderData().graphics.windStrength;
		}
		return result;
	}

	bool skyParams(const SystemsModule::RenderData& renderData, SkyParams& out) {
		const auto sky = sceneSky();
		if (!sky) {
			return false;
		}
		const auto toSun = sky->toSun();
		const auto sun = sunTransmittance(toSun) * renderData.graphics.sunIntensity * sky->sunThrough;
		// Unjittered on the CPU side, and of the camera's turn and projection alone: what it gives back is a point from the
		// eye. With the eye's place in it too, a thousand metres from the world's middle, the floats' rounding of its
		// inverse turned the sky's direction another way by up to half a pixel each frame the eye moved: the sky trembled
		// as one walked.
		{
			auto turned = renderData.current.view;
			turned[3][0] = turned[3][1] = turned[3][2] = 0.f;
			out.invViewProj = Math::inverse(renderData.current.projection * turned);
		}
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
		out.paint[12][3] = sky->storm;
		clouds(out.clouds);
		return true;
	}

	namespace {
		// What the sky's tables hold on the device, made as they are first asked for. Let go of with the device (Render::DeviceLife)
		// and made again as they are next asked for; the pictures read from files are TextureHandler's, asked of it each time.
		struct SkyTables {
			SkyTexture shape;
			SkyTexture detail;
			SamplerHandle weatherSampler;
			// The sky seen every way round, three written in turn (skyTexture).
			SkyTexture sky;
			std::array<TextureHandle, 3> ring{};
			size_t written = 0;
			Math::Vec3 bakedFor{ 0.f, -2.f, 0.f };

			void letGo() {
				auto* rhi = Engine::instance()->rhi();
				for (auto* volume : { &shape, &detail }) {
					if (volume->texture) {
						rhi->destroyTexture(volume->texture);
					}
					if (volume->sampler) {
						rhi->destroySampler(volume->sampler);
					}
					*volume = {};
				}
				for (auto* sampler : { &weatherSampler, &sky.sampler }) {
					if (*sampler) {
						rhi->destroySampler(*sampler);
					}
					*sampler = {};
				}
				for (auto& texture : ring) {
					if (texture) {
						rhi->destroyTexture(texture);
					}
					texture = {};
				}
				sky = {};
				written = 0;
				bakedFor = { 0.f, -2.f, 0.f };
			}
		};

		SkyTables& tables() {
			static SkyTables all;
			static Render::DeviceLife::Membership life("sky tables", Render::DeviceLife::Layer::Assets, [] { all.letGo(); }, [] {});
			return all;
		}

		SkyTexture fileTexture(const char* path) {
			const auto* texture = AssetsModule::TextureHandler::instance()->loadTexture(path);
			return texture ? SkyTexture{ texture->texture, texture->sampler } : SkyTexture{};
		}
	}

	SkyTexture cloudTexture() {
		return fileTexture("textures/sky/clouds.png");
	}

	SkyTexture cloudShape() {
		auto& shape = tables().shape;
		if (!shape.texture) {
			shape = loadVolume("textures/sky/cloud_shape.vol");
		}
		return shape;
	}

	SkyTexture cloudDetail() {
		auto& detail = tables().detail;
		if (!detail.texture) {
			detail = loadVolume("textures/sky/cloud_detail.vol");
		}
		return detail;
	}

	SkyTexture cloudWeather() {
		auto& sampler = tables().weatherSampler;
		if (!sampler) {
			SamplerDesc desc;
			desc.addressU = AddressMode::Repeat;
			desc.addressV = AddressMode::Repeat;
			sampler = Engine::instance()->rhi()->createSampler(desc);
		}
		return { fileTexture("textures/sky/cloud_weather.png").texture, sampler };
	}

	namespace {
		constexpr uint32_t kSkyWidth = 128;
		constexpr uint32_t kSkyHeight = 32;

		// The sky's colour seen every way round and up, for the sun `toSun`, a row on each core.
		void bakeSky(const Math::Vec3& toSun, std::vector<float>& texels) {
			texels.resize(static_cast<size_t>(kSkyWidth) * kSkyHeight * 4);
			std::vector<uint32_t> rows(kSkyHeight);
			std::iota(rows.begin(), rows.end(), 0u);
			SFE::Tasks::forEach(rows.begin(), rows.end(), [&](const uint32_t row) {
				const float v = (static_cast<float>(row) + 0.5f) / kSkyHeight;
				const float height = v * v;
				const float across = std::sqrt((std::max)(1.f - height * height, 0.f));
				for (uint32_t column = 0; column < kSkyWidth; ++column) {
					const float azimuth = ((static_cast<float>(column) + 0.5f) / kSkyWidth - 0.5f) * 6.2831853f;
					const auto color = radiance({ std::cos(azimuth) * across, height, std::sin(azimuth) * across }, toSun);
					const size_t at = (static_cast<size_t>(row) * kSkyWidth + column) * 4;
					texels[at] = color.x;
					texels[at + 1] = color.y;
					texels[at + 2] = color.z;
					texels[at + 3] = 1.f;
				}
			});
		}
	}

	bool sunMoved(const Math::Vec3& bakedFor, const Math::Vec3& toSun) {
		const float apart = Math::dot(Math::normalize(bakedFor), Math::normalize(toSun));
		return !(apart >= 0.99984770f); // cos 1 degree; any not a number moved
	}

	namespace {
		// Whether the sky shown was baked for another sun than the scene's now, or none is yet, and the frame whose sun that is
		// (the device's thread writes them, the first first), told to what waits for the picture.
		std::atomic<uint32_t> gSkyBehind{ 0 };
		std::atomic<uint64_t> gSkyOn{ 0 };
		const Pending::Source gSkyPending("sky", [] { return size_t{ gSkyBehind.load() }; }, [] { return Pending::onDevice(gSkyOn.load()); });
	}

	SkyTexture skyTexture() {
		// Three written in turn, each by then read by no frame still in flight: made anew each time (and the old freed),
		// or written over while frames still read it, it held the driver up for seconds at a time.
		auto& sky = tables().sky;
		auto& ring = tables().ring;
		auto& written = tables().written;
		auto& bakedFor = tables().bakedFor;
		// When it was last baked, on the simulation's clock: a sun on the move is baked again at most every 0.1 s of the
		// world's time, so a frame stepped shows the same sky on every run.
		static double bakedAt = 0.0;
		// A bake on the workers, for the sun `bakingFor` at `bakingAt`: taken in once done (Clocks::ready: waited for when
		// frames step the world). Baked on the main thread, a sun on the move held it up a couple of milliseconds every
		// tenth of a second.
		static Tasks::Handle baking;
		static std::vector<float> baked;
		static Math::Vec3 bakingFor;
		static double bakingAt = 0.0;

		auto* rhi = Engine::instance()->rhi();
		const double now = Clocks::simulation();
		if (!sky.sampler) {
			SamplerDesc desc;
			desc.addressU = AddressMode::Repeat;
			sky.sampler = rhi->createSampler(desc);
		}
		const auto upload = [&](const std::vector<float>& texels) {
			written = (written + 1) % ring.size();
			if (ring[written]) {
				rhi->updateTexture(ring[written], 0, 0, kSkyWidth, kSkyHeight, TextureFormat::RGBA32F, texels.data());
			}
			else {
				TextureDesc desc;
				desc.width = kSkyWidth;
				desc.height = kSkyHeight;
				desc.format = TextureFormat::RGBA32F;
				desc.debugName = "Atmosphere sky";
				ring[written] = rhi->createTexture(desc, texels.data());
			}
			sky.texture = ring[written];
		};
		if (baking.valid() && Clocks::ready(baking)) {
			baking = {};
			upload(baked);
			bakedFor = bakingFor;
			bakedAt = bakingAt;
		}

		const auto scene = sceneSky();
		const Math::Vec3 toSun = scene ? scene->toSun() : Math::Vec3{ 0.f, 1.f, 0.f };
		const bool moved = toSun.x != bakedFor.x || toSun.y != bakedFor.y || toSun.z != bakedFor.z;
		gSkyBehind.store(!sky.texture || sunMoved(bakedFor, toSun) ? 1u : 0u);
		gSkyOn.store(Pending::drawn());
		if (sky.texture && (!moved || baking.valid() || (now >= bakedAt && now - bakedAt < 0.1))) {
			return sky;
		}
		// The first one there and then: there is none to show meanwhile.
		if (!sky.texture) {
			bakeSky(toSun, baked);
			upload(baked);
			bakedFor = toSun;
			bakedAt = now;
			return sky;
		}
		bakingFor = toSun;
		bakingAt = now;
		baking = Tasks::run([toSun] { bakeSky(toSun, baked); }, Tasks::Priority::Normal, "Sky bake");
		return sky;
	}
}

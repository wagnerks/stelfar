#include "IblBaker.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <functional>
#include <vector>

#include "mathModule/Angles.h"
#include "multithreading/Tasks.h"

#include "renderModule/Environment.h"

namespace SFE::Render {
	namespace {
		// The cube a face the maps are worked out from, and the reflections' largest mip is, for a studio's light; an
		// environment's is half its map's side.
		constexpr int kStudioSize = 64;
		constexpr int kIrrSize = 16;
		// The cube the ambient light is gathered from: the 128 directions of a texel miss what is finer.
		constexpr int kIrrFrom = 64;
		constexpr int kPreMips = 5;
		constexpr int kLutSize = 128;
		constexpr int kSamples = 32;

		struct F3 {
			float x, y, z;
		};

		F3 add(F3 a, F3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
		F3 mul(F3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
		F3 mul(F3 a, F3 b) { return { a.x * b.x, a.y * b.y, a.z * b.z }; }

		float dot3(F3 a, F3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

		F3 norm(F3 v) {
			const float l = std::sqrt(dot3(v, v));
			if (l < 1e-8f) {
				return { 0.f, 1.f, 0.f };
			}
			return mul(v, 1.f / l);
		}

		F3 faceDir(int face, float u, float v) {
			switch (face) {
			case 0: return norm({ 1.f, -v, -u });
			case 1: return norm({ -1.f, -v, u });
			case 2: return norm({ u, 1.f, v });
			case 3: return norm({ u, -1.f, -v });
			case 4: return norm({ u, -v, 1.f });
			default: return norm({ -u, -v, -1.f });
			}
		}

		void dirToUv(F3 d, int& face, float& u, float& v) {
			const float ax = std::fabs(d.x);
			const float ay = std::fabs(d.y);
			const float az = std::fabs(d.z);
			if (ax >= ay && ax >= az) {
				if (d.x > 0.f) {
					face = 0;
					u = -d.z / ax;
					v = -d.y / ax;
				}
				else {
					face = 1;
					u = d.z / ax;
					v = -d.y / ax;
				}
			}
			else if (ay >= az) {
				if (d.y > 0.f) {
					face = 2;
					u = d.x / ay;
					v = d.z / ay;
				}
				else {
					face = 3;
					u = d.x / ay;
					v = -d.z / ay;
				}
			}
			else if (d.z > 0.f) {
				face = 4;
				u = d.x / az;
				v = -d.y / az;
			}
			else {
				face = 5;
				u = -d.x / az;
				v = -d.y / az;
			}
			u = u * 0.5f + 0.5f;
			v = v * 0.5f + 0.5f;
		}

		F3 skyColor(F3 dir) {
			dir = norm(dir);
			const float up = dir.y * 0.5f + 0.5f;
			F3 col{
				0.16f + 0.08f * up,
				0.16f + 0.09f * up,
				0.17f + 0.11f * up
			};
			if (dir.y < -0.15f) {
				col = { 0.10f, 0.095f, 0.09f };
			}

			auto addArea = [&](F3 lightDir, float sharpness, float intensity, F3 color) {
				const float w = std::pow((std::max)(0.f, dot3(dir, norm(lightDir))), sharpness);
				col = add(col, mul(color, w * intensity));
			};
			// Studio key / fill / rim — bright enough for dielectric catchlights.
			addArea({ 0.42f, 0.78f, 0.48f }, 28.f, 22.f, { 1.f, 0.97f, 0.92f });
			addArea({ -0.62f, 0.38f, 0.35f }, 14.f, 5.5f, { 0.65f, 0.75f, 1.f });
			addArea({ -0.15f, 0.22f, -0.96f }, 22.f, 10.f, { 1.f, 0.94f, 0.86f });
			return col;
		}

		// The environment as a cube, each level after the first the mean of 2 x 2 texels of the one before, so a direction
		// that stands for many reads what they all see: a few texels far brighter than the rest are spread over it, never
		// hit by one ray in a hundred and missed by the others (sparks).
		struct EnvCube {
			std::vector<std::vector<float>> levels;
			int size = 0;

			void build(const int side, const std::function<F3(F3)>& radiance) {
				size = side;
				auto& first = levels.emplace_back(static_cast<size_t>(6) * side * side * 4);
				Tasks::forEach(static_cast<size_t>(6) * side, [&](const size_t row) {
					const int face = static_cast<int>(row) / side, y = static_cast<int>(row) % side;
					for (int x = 0; x < side; ++x) {
						put(first, side, face, x, y, radiance(texelDir(side, face, x, y)));
					}
				});
				for (int below = side / 2; below >= 1; below /= 2) {
					const auto& from = levels.back();
					std::vector<float> level(static_cast<size_t>(6) * below * below * 4);
					for (int face = 0; face < 6; ++face) {
						for (int y = 0; y < below; ++y) {
							for (int x = 0; x < below; ++x) {
								F3 sum{ 0.f, 0.f, 0.f };
								for (int i = 0; i < 4; ++i) {
									sum = add(sum, get(from, below * 2, face, x * 2 + (i & 1), y * 2 + (i >> 1)));
								}
								put(level, below, face, x, y, mul(sum, 0.25f));
							}
						}
					}
					levels.push_back(std::move(level));
				}
			}

			static F3 texelDir(const int side, const int face, const int x, const int y) {
				return faceDir(face, 2.f * (static_cast<float>(x) + 0.5f) / static_cast<float>(side) - 1.f,
					2.f * (static_cast<float>(y) + 0.5f) / static_cast<float>(side) - 1.f);
			}
			static void put(std::vector<float>& texels, const int side, const int face, const int x, const int y, const F3 c) {
				const size_t i = ((static_cast<size_t>(face) * side + y) * side + x) * 4;
				texels[i] = c.x;
				texels[i + 1] = c.y;
				texels[i + 2] = c.z;
				texels[i + 3] = 1.f;
			}
			static F3 get(const std::vector<float>& texels, const int side, const int face, const int x, const int y) {
				const size_t i = ((static_cast<size_t>(face) * side + y) * side + x) * 4;
				return { texels[i], texels[i + 1], texels[i + 2] };
			}

			// Between the four texels round `dir` in one level, within its face.
			F3 at(const F3 dir, const int level) const {
				const int side = (std::max)(size >> level, 1);
				int face = 0;
				float u = 0.f, v = 0.f;
				dirToUv(dir, face, u, v);
				const float most = static_cast<float>(side - 1);
				const float fx = std::clamp(u * static_cast<float>(side) - 0.5f, 0.f, most);
				const float fy = std::clamp(v * static_cast<float>(side) - 0.5f, 0.f, most);
				const int x0 = static_cast<int>(fx), y0 = static_cast<int>(fy);
				const int x1 = (std::min)(x0 + 1, side - 1), y1 = (std::min)(y0 + 1, side - 1);
				const float tx = fx - static_cast<float>(x0), ty = fy - static_cast<float>(y0);
				const auto& texels = levels[level];
				return add(mul(add(mul(get(texels, side, face, x0, y0), 1.f - tx), mul(get(texels, side, face, x1, y0), tx)), 1.f - ty),
					mul(add(mul(get(texels, side, face, x0, y1), 1.f - tx), mul(get(texels, side, face, x1, y1), tx)), ty));
			}
			// And between two levels: what a ray that stands for `solidAngle` of the sphere sees.
			F3 seen(const F3 dir, const float solidAngle) const {
				const float texel = 4.f * Math::kPi / (6.f * static_cast<float>(size) * static_cast<float>(size));
				const float level = std::clamp(0.5f * std::log2((std::max)(solidAngle / texel, 1.f)), 0.f, static_cast<float>(levels.size() - 1));
				const int below = static_cast<int>(level);
				const float t = level - static_cast<float>(below);
				const F3 fine = at(dir, below);
				return t > 0.f ? add(mul(fine, 1.f - t), mul(at(dir, below + 1), t)) : fine;
			}
		};

		float radicalInverseVdC(uint32_t bits) {
			bits = (bits << 16u) | (bits >> 16u);
			bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
			bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
			bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
			bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
			return static_cast<float>(bits) * 2.3283064365386963e-10f;
		}

		void hammersley(uint32_t i, uint32_t n, float& u, float& v) {
			u = static_cast<float>(i) / static_cast<float>(n);
			v = radicalInverseVdC(i);
		}

		F3 importanceSampleGGX(float xi1, float xi2, F3 n, float roughness) {
			const float a = roughness * roughness;
			const float phi = 2.f * Math::kPi * xi1;
			const float cosTheta = std::sqrt((1.f - xi2) / (1.f + (a * a - 1.f) * xi2));
			const float sinTheta = std::sqrt(1.f - cosTheta * cosTheta);
			const F3 h{
				std::cos(phi) * sinTheta,
				std::sin(phi) * sinTheta,
				cosTheta
			};
			const F3 up = std::fabs(n.z) < 0.999f ? F3{ 0.f, 0.f, 1.f } : F3{ 1.f, 0.f, 0.f };
			const F3 tangent = norm({
				up.y * n.z - up.z * n.y,
				up.z * n.x - up.x * n.z,
				up.x * n.y - up.y * n.x
			});
			const F3 bitangent{
				n.y * tangent.z - n.z * tangent.y,
				n.z * tangent.x - n.x * tangent.z,
				n.x * tangent.y - n.y * tangent.x
			};
			return norm(add(add(mul(tangent, h.x), mul(bitangent, h.y)), mul(n, h.z)));
		}

		float geometrySchlickGGX(float nDotV, float roughness) {
			const float k = (roughness * roughness) / 2.f;
			return nDotV / (nDotV * (1.f - k) + k);
		}

		float geometrySmith(float nDotV, float nDotL, float roughness) {
			return geometrySchlickGGX(nDotV, roughness) * geometrySchlickGGX(nDotL, roughness);
		}

		void writeRgba(std::vector<float>& dst, int i, F3 c) {
			dst[i] = c.x;
			dst[i + 1] = c.y;
			dst[i + 2] = c.z;
			dst[i + 3] = 1.f;
		}

		void uploadCube(RenderHardwareInterface* rhi, TextureHandle tex, int size, int mip, const std::vector<float>& faces) {
			const size_t faceBytes = static_cast<size_t>(size) * static_cast<size_t>(size) * 4u * sizeof(float);
			rhi->updateCubeMip(tex, static_cast<uint32_t>(mip), faces.data(), faceBytes);
		}
	}

	IblTexels computeIbl(const Environment::Baked* environment, const float gain, const float matte) {
		IblTexels texels;
		EnvCube env;
		if (environment) {
			texels.size = (std::max)(static_cast<int>(std::bit_floor(environment->size)) / 2, 1 << (kPreMips - 1));
			env.build(texels.size, [&](const F3 dir) {
				const auto c = environment->sample({ dir.x, dir.y, dir.z }) * gain;
				return F3{ c.x, c.y, c.z };
			});
		}
		else {
			texels.size = kStudioSize;
			env.build(texels.size, skyColor);
		}
		int ambientFrom = 0;
		while ((texels.size >> ambientFrom) > kIrrFrom) {
			++ambientFrom;
		}

		auto& irr = texels.irradiance;
		irr.resize(6 * kIrrSize * kIrrSize * 4);
		for (int face = 0; face < 6; ++face) {
			for (int y = 0; y < kIrrSize; ++y) {
				for (int x = 0; x < kIrrSize; ++x) {
					const float u = 2.f * (static_cast<float>(x) + 0.5f) / static_cast<float>(kIrrSize) - 1.f;
					const float v = 2.f * (static_cast<float>(y) + 0.5f) / static_cast<float>(kIrrSize) - 1.f;
					const F3 n = faceDir(face, u, v);
					const F3 up = std::fabs(n.z) < 0.999f ? F3{ 0.f, 0.f, 1.f } : F3{ 1.f, 0.f, 0.f };
					const F3 tangent = norm({
						up.y * n.z - up.z * n.y,
						up.z * n.x - up.x * n.z,
						up.x * n.y - up.y * n.x
					});
					const F3 bitangent{
						n.y * tangent.z - n.z * tangent.y,
						n.z * tangent.x - n.x * tangent.z,
						n.x * tangent.y - n.y * tangent.x
					};

					F3 acc{ 0.f, 0.f, 0.f };
					float weight = 0.f;
					const int phiSteps = 16;
					const int thetaSteps = 8;
					for (int ip = 0; ip < phiSteps; ++ip) {
						const float phi = (static_cast<float>(ip) + 0.5f) / static_cast<float>(phiSteps) * 2.f * Math::kPi;
						for (int it = 0; it < thetaSteps; ++it) {
							const float theta = (static_cast<float>(it) + 0.5f) / static_cast<float>(thetaSteps) * 0.5f * Math::kPi;
							const float sinT = std::sin(theta);
							const float cosT = std::cos(theta);
							const F3 l = norm(add(add(mul(tangent, std::cos(phi) * sinT), mul(bitangent, std::sin(phi) * sinT)), mul(n, cosT)));
							acc = add(acc, mul(env.at(l, ambientFrom), cosT * sinT));
							weight += cosT * sinT;
						}
					}
					writeRgba(irr, ((face * kIrrSize + y) * kIrrSize + x) * 4, mul(acc, matte / weight));
				}
			}
		}

		// A mirror's level is the environment itself; the rougher ones each the mean over the lobe of microfacets of their
		// roughness, a ray standing for as much of the sphere as its chance to be drawn leaves it.
		texels.prefilter.push_back(env.levels.front());
		for (int mip = 1; mip < kPreMips; ++mip) {
			const int size = texels.size >> mip;
			const float roughness = static_cast<float>(mip) / static_cast<float>(kPreMips - 1);
			const float a2 = roughness * roughness * roughness * roughness;
			auto& pre = texels.prefilter.emplace_back(static_cast<size_t>(6) * size * size * 4);
			Tasks::forEach(static_cast<size_t>(6) * size, [&](const size_t row) {
				const int face = static_cast<int>(row) / size, y = static_cast<int>(row) % size;
				for (int x = 0; x < size; ++x) {
					const F3 n = EnvCube::texelDir(size, face, x, y);
					F3 acc{ 0.f, 0.f, 0.f };
					float weight = 0.f;
					for (int i = 0; i < kSamples; ++i) {
						float xi1 = 0.f;
						float xi2 = 0.f;
						hammersley(static_cast<uint32_t>(i), static_cast<uint32_t>(kSamples), xi1, xi2);
						const F3 h = importanceSampleGGX(xi1, xi2, n, roughness);
						// Seen from straight ahead, so the half vector's angle to the normal is that to the eye.
						const float nDotH = dot3(n, h);
						const F3 l = norm(add(mul(h, 2.f * nDotH), mul(n, -1.f)));
						const float nDotL = dot3(n, l);
						if (nDotL > 0.f) {
							const float d = nDotH * nDotH * (a2 - 1.f) + 1.f;
							const float chance = a2 / (Math::kPi * d * d) * 0.25f;
							acc = add(acc, mul(env.seen(l, 1.f / (static_cast<float>(kSamples) * chance)), nDotL));
							weight += nDotL;
						}
					}
					EnvCube::put(pre, size, face, x, y, weight > 0.f ? mul(acc, 1.f / weight) : acc);
				}
			});
		}

		auto& lut = texels.brdfLut;
		lut.resize(kLutSize * kLutSize * 4);
		for (int y = 0; y < kLutSize; ++y) {
			for (int x = 0; x < kLutSize; ++x) {
				const float nDotV = (static_cast<float>(x) + 0.5f) / static_cast<float>(kLutSize);
				const float roughness = (static_cast<float>(y) + 0.5f) / static_cast<float>(kLutSize);
				const F3 vDir{ std::sqrt(1.f - nDotV * nDotV), 0.f, nDotV };
				const F3 n{ 0.f, 0.f, 1.f };

				float a = 0.f;
				float b = 0.f;
				for (int i = 0; i < kSamples; ++i) {
					float xi1 = 0.f;
					float xi2 = 0.f;
					hammersley(static_cast<uint32_t>(i), static_cast<uint32_t>(kSamples), xi1, xi2);
					const F3 h = importanceSampleGGX(xi1, xi2, n, roughness < 0.04f ? 0.04f : roughness);
					F3 l = add(mul(h, 2.f * dot3(vDir, h)), mul(vDir, -1.f));
					l = norm(l);
					const float nDotL = l.z > 0.f ? l.z : 0.f;
					const float nDotH = h.z > 0.f ? h.z : 0.f;
					const float vDotH = dot3(vDir, h);
					const float vDotHClamped = vDotH > 0.f ? vDotH : 0.f;
					if (nDotL > 0.f) {
						const float g = geometrySmith(nDotV, nDotL, roughness < 0.04f ? 0.04f : roughness);
						const float gVis = (g * vDotHClamped) / (nDotH * nDotV + 1e-5f);
						const float fc = std::pow(1.f - vDotHClamped, 5.f);
						a += (1.f - fc) * gVis;
						b += fc * gVis;
					}
				}
				a /= static_cast<float>(kSamples);
				b /= static_cast<float>(kSamples);
				const int i = (y * kLutSize + x) * 4;
				lut[i] = a;
				lut[i + 1] = b;
				lut[i + 2] = 0.f;
				lut[i + 3] = 1.f;
			}
		}

		return texels;
	}

	void uploadIbl(RenderHardwareInterface* rhi, const IblTexels& texels, IblMaps& maps) {
		// The maps made the first time, the BRDF table in them then, as it is the same whatever the sky.
		if (!maps.irradiance) {
			TextureDesc irrDesc;
			irrDesc.width = kIrrSize;
			irrDesc.height = kIrrSize;
			irrDesc.dimension = TextureDimension::Cube;
			irrDesc.format = TextureFormat::RGBA32F;
			irrDesc.mipLevels = 1;
			irrDesc.debugName = "Sky light irradiance";
			irrDesc.always = "the light of the sky, read every frame";
			maps.irradiance = own(rhi->createTexture(irrDesc, nullptr));

			TextureDesc lutDesc;
			lutDesc.width = kLutSize;
			lutDesc.height = kLutSize;
			lutDesc.format = TextureFormat::RGBA32F;
			lutDesc.debugName = "Sky light BRDF table";
			lutDesc.always = "the light of the sky, read every frame";
			maps.brdfLut = own(rhi->createTexture(lutDesc, texels.brdfLut.data()));

			SamplerDesc cubeSamp;
			cubeSamp.minFilter = FilterMode::Linear;
			cubeSamp.magFilter = FilterMode::Linear;
			cubeSamp.addressU = AddressMode::ClampToEdge;
			cubeSamp.addressV = AddressMode::ClampToEdge;
			cubeSamp.addressW = AddressMode::ClampToEdge;
			maps.irradianceSampler = own(rhi->createSampler(cubeSamp));

			SamplerDesc mipSamp = cubeSamp;
			mipSamp.minFilter = FilterMode::LinearMipmapLinear;
			maps.prefilterSampler = own(rhi->createSampler(mipSamp));

			maps.lutSampler = own(rhi->createSampler(cubeSamp));
		}
		// Of the environment's own fineness: another where one of another is given.
		if (!maps.prefilter || maps.size != texels.size) {
			TextureDesc preDesc;
			preDesc.width = static_cast<uint32_t>(texels.size);
			preDesc.height = static_cast<uint32_t>(texels.size);
			preDesc.dimension = TextureDimension::Cube;
			preDesc.format = TextureFormat::RGBA32F;
			preDesc.mipLevels = kPreMips;
			preDesc.debugName = "Sky light reflections";
			preDesc.always = "the light of the sky, read every frame";
			maps.prefilter = own(rhi->createTexture(preDesc, nullptr));
			maps.size = texels.size;
		}
		uploadCube(rhi, maps.irradiance, kIrrSize, 0, texels.irradiance);
		for (int mip = 0; mip < kPreMips; ++mip) {
			uploadCube(rhi, maps.prefilter, (std::max)(texels.size >> mip, 1), mip, texels.prefilter[mip]);
		}
	}
}

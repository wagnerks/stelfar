#pragma once

#include <algorithm>
#include <cmath>
#include "mathModule/Forward.h"

namespace SFE::Render {
	// Two exponentially stratified scattering populations around an opaque core.
	// Lengths are in metres, scattering coefficients in inverse metres. Coordinates
	// are relative to the centre, kept in double precision even close to the core.
	struct ScatteringShell {
		double innerRadius, outerRadius;
		double rayleigh[3], mie;
		double rayleighHeight, mieHeight, anisotropy;

		struct Point {
			double x, y, z;
		};
		struct Segment {
			double start{}, end{};
			bool hitsCore{};
		};

		Segment segment(Point p, Point direction) const {
			const auto d = normalized(direction);
			const double b = dot(p, d);
			const double r2 = dot(p, p);
			const double outer = b*b - (r2 - outerRadius*outerRadius);
			if (outer <= 0.0 || r2 < innerRadius*innerRadius) {
				return {};
			}
			const double root = std::sqrt(outer);
			Segment span{ (std::max)(0.0, -b - root), (std::max)(0.0, -b + root) };
			const double inner = b*b - (r2 - innerRadius*innerRadius);
			if (b < 0.0 && inner > 0.0) {
				span.end = (std::max)(span.start, -b - std::sqrt(inner));
				span.hitsCore = true;
			}
			return span;
		}

		Math::Vec3 transmission(Point eye, Point direction) const {
			const auto d = normalized(direction);
			const auto ray = segment(eye, d);
			if (ray.hitsCore) {
				return {};
			}
			double depthR{}, depthM{};
			depths(add(eye, mul(d, ray.start)), d, ray.end - ray.start, 32, depthR, depthM);
			const auto channel = [&](int i) {
				return static_cast<float>(std::exp(-rayleigh[i]*depthR - mie*depthM));
			};
			return { channel(0), channel(1), channel(2) };
		}

		Math::Vec3 radiance(Point eye, Point view, Point light) const {
			constexpr int steps = 10;
			const auto dir = normalized(view);
			const auto toLight = normalized(light);
			const auto span = segment(eye, dir);
			if (span.end <= span.start) {
				return {};
			}
			const double stepLen = (span.end - span.start) / steps;
			double sumR[3]{}, sumM[3]{};
			double depthR{}, depthM{};
			for (int i = 0; i < steps; ++i) {
				const auto p = add(eye, mul(dir, span.start + stepLen * (i + 0.5)));
				const double h = (std::max)(length(p) - innerRadius, 0.0);
				const double dR = std::exp(-h / rayleighHeight) * stepLen;
				const double dM = std::exp(-h / mieHeight) * stepLen;
				depthR += dR;
				depthM += dM;
				const auto lit = segment(p, toLight);
				if (lit.hitsCore) {
					continue;
				}
				double lightR{}, lightM{};
				depths(p, toLight, lit.end, 4, lightR, lightM);
				for (int c = 0; c < 3; ++c) {
					const double attenuation = std::exp(-(mie * (depthM + lightM) + rayleigh[c] * (depthR + lightR)));
					sumR[c] += dR * attenuation;
					sumM[c] += dM * attenuation;
				}
			}
			constexpr double pi = 3.14159265358979;
			const double mu = dot(dir, toLight);
			const double g2 = anisotropy * anisotropy;
			const double phaseR = 3.0 / (16.0 * pi) * (1.0 + mu * mu);
			const double phaseM = 3.0 / (8.0 * pi) * ((1.0 - g2) * (1.0 + mu * mu))
				/ (std::pow(1.0 + g2 - 2.0 * mu * anisotropy, 1.5) * (2.0 + g2));
			const auto channel = [&](int c) {
				return static_cast<float>(sumR[c] * phaseR * rayleigh[c] + sumM[c] * phaseM * mie);
			};
			return { channel(0), channel(1), channel(2) };
		}

	private:
		static Point add(Point a, Point b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
		static Point mul(Point a, double s) { return { a.x * s, a.y * s, a.z * s }; }
		static double dot(Point a, Point b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
		static double length(Point a) { return std::sqrt(dot(a, a)); }
		static Point normalized(Point a) {
			const double l = length(a);
			return l > 1e-12 ? mul(a, 1.0 / l) : Point{ 0.0, 1.0, 0.0 };
		}

		void depths(Point p, Point dir, double reach, int steps, double& r, double& m) const {
			const double len = reach / steps;
			for (int j = 0; j < steps; ++j) {
				const auto q = add(p, mul(dir, len * (j + 0.5)));
				const double h = (std::max)(length(q) - innerRadius, 0.0);
				r += std::exp(-h / rayleighHeight) * len;
				m += std::exp(-h / mieHeight) * len;
			}
		}
	};
}

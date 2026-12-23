#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <type_traits>

#include <bit>

// The functions of <cmath> whose last bit the standard leaves to each system's library, worked out here by nothing but
// what IEEE 754 sets to the bit (+ - * / sqrt): the same number on every system and compiler. For what two machines work out
// apart and must agree on: a world laid out from a seed on each player's own, where a choice between two ways nearly alike
// turns on the last bit. What the library may be asked for there as well, exact everywhere: sqrt, floor, ceil, round, lround,
// fmod, remainder, abs.
//
// Of a float each is worked out in double and rounded once: the float nearest the true value but for one in some hundred
// millions. Of a double, within two of the last place.
//
// The series are those of fdlibm (e_exp.c, e_log.c, k_sin.c, k_cos.c, e_rem_pio2.c, s_atan.c):
//   Copyright (C) 1993 by Sun Microsystems, Inc. All rights reserved.
//   Developed at SunSoft, a Sun Microsystems, Inc. business.
//   Permission to use, copy, modify, and distribute this software is freely granted, provided that this notice is preserved.
namespace SFE::Math::Portable {
	namespace Detail {
		constexpr double kPi = 3.14159265358979311600e+00;
		constexpr double kPiLow = 1.2246467991473531772e-16; // pi less kPi

		// x less the nearest whole number of quarter turns (`quarter`, of which the last two bits count), in two parts.
		struct Reduced {
			double high;
			double low;
			int quarter;
		};
		inline Reduced reduced(double x) {
			constexpr double kInverse = 6.36619772367581382433e-01;
			constexpr double kFirst = 1.57079632673412561417e+00;
			constexpr double kSecond = 6.07710050630396597660e-11;
			constexpr double kThird = 2.02226624871116645580e-21;
			constexpr double kThirdLow = 8.47842766036889956997e-32;
			// Past what the three parts of a quarter turn hold to the bit, whole turns are taken off first.
			if (!(std::fabs(x) < 1e6)) {
				x = std::fmod(x, 2.0 * kPi);
			}
			const double turns = std::floor(x * kInverse + 0.5);
			const double first = x - turns * kFirst;
			const double second = turns * kSecond;
			const double left = first - second;
			const double third = turns * kThird - ((first - left) - second);
			const double after = left - third;
			const double last = turns * kThirdLow - ((left - after) - third);
			const double high = after - last;
			return { high, (after - high) - last, static_cast<int>(static_cast<int64_t>(turns) & 3) };
		}

		inline double sine(const double x, const double low) {
			const double z = x * x;
			const double v = z * x;
			const double r = 8.33333333332248946124e-03
				+ z * (-1.98412698298579493134e-04 + z * (2.75573137070700676789e-06 + z * (-2.50507602534068634195e-08 + z * 1.58969099521155010221e-10)));
			return x - ((z * (0.5 * low - v * r) - low) - v * -1.66666666666666324348e-01);
		}

		inline double cosine(const double x, const double low) {
			const double z = x * x;
			const double r = z * (4.16666666666666019037e-02 + z * (-1.38888888888741095749e-03 + z * (2.48015872894767294178e-05
				+ z * (-2.75573143513906633035e-07 + z * (2.08757232129817482790e-09 + z * -1.13596475577881948265e-11)))));
			const double half = 0.5 * z;
			const double whole = 1.0 - half;
			return whole + (((1.0 - whole) - half) + (z * r - x * low));
		}

		inline double sin(const double x) {
			const Reduced at = reduced(x);
			const double size = (at.quarter & 1) ? cosine(at.high, at.low) : sine(at.high, at.low);
			return (at.quarter & 2) ? -size : size;
		}

		inline double cos(const double x) {
			const Reduced at = reduced(x);
			const double size = (at.quarter & 1) ? sine(at.high, at.low) : cosine(at.high, at.low);
			return at.quarter == 1 || at.quarter == 2 ? -size : size;
		}

		// 2 to a whole power, `to` within -1022..1023.
		inline double twoTo(const int to) {
			return std::bit_cast<double>(static_cast<uint64_t>(to + 1023) << 52);
		}

		inline double exp(const double x) {
			if (std::isnan(x)) {
				return x;
			}
			if (x > 7.09782712893383973096e+02) {
				return std::numeric_limits<double>::infinity();
			}
			if (x < -7.45133219101941108420e+02) {
				return 0.0;
			}
			const double twos = std::floor(x * 1.44269504088896338700e+00 + 0.5);
			const double high = x - twos * 6.93147180369123816490e-01;
			const double low = twos * 1.90821492927058770002e-10;
			const double r = high - low;
			const double t = r * r;
			const double c = r - t * (1.66666666666666019037e-01 + t * (-2.77777777770155933842e-03 + t * (6.61375632143793436117e-05
				+ t * (-1.65339022054652515390e-06 + t * 4.13813679705723846039e-08))));
			const double y = 1.0 - ((low - (r * c) / (2.0 - c)) - high);
			// In two halves: the whole power may lie past what one double holds where the result does not.
			const int power = static_cast<int>(twos);
			return y * twoTo(power / 2) * twoTo(power - power / 2);
		}

		inline double log(double x) {
			if (std::isnan(x) || x < 0.0) {
				return std::numeric_limits<double>::quiet_NaN();
			}
			if (x == 0.0) {
				return -std::numeric_limits<double>::infinity();
			}
			if (std::isinf(x)) {
				return x;
			}
			int twos = 0;
			if (x < std::numeric_limits<double>::min()) {
				x *= 18014398509481984.0; // 2^54
				twos = -54;
			}
			uint64_t bits = std::bit_cast<uint64_t>(x);
			twos += static_cast<int>(bits >> 52) - 1023;
			bits = (bits & 0x000FFFFFFFFFFFFFull) | 0x3FF0000000000000ull;
			double m = std::bit_cast<double>(bits);
			if (m > 1.41421356237309514547) {
				m *= 0.5;
				++twos;
			}
			const double f = m - 1.0;
			const double s = f / (2.0 + f);
			const double z = s * s;
			const double w = z * z;
			const double even = w * (3.999999999940941908e-01 + w * (2.222219843214978396e-01 + w * 1.531383769920937332e-01));
			const double odd = z * (6.666666666666735130e-01 + w * (2.857142874366239149e-01 + w * (1.818357216161805012e-01 + w * 1.479819860511658591e-01)));
			const double half = 0.5 * f * f;
			const double k = twos;
			return k * 6.93147180369123816490e-01 - ((half - (s * (half + (even + odd)) + k * 1.90821492927058770002e-10)) - f);
		}

		inline double atan(const double x) {
			constexpr double kHigh[] = { 4.63647609000806093515e-01, 7.85398163397448278999e-01, 9.82793723247329054082e-01, 1.57079632679489655800e+00 };
			constexpr double kLow[] = { 2.26987774529616870924e-17, 3.06161699786838301793e-17, 1.39033110312309984516e-17, 6.12323399573676603587e-17 };
			if (std::isnan(x)) {
				return x;
			}
			const double size = std::fabs(x);
			int from = -1;
			double t = size;
			if (size >= 2.4375) {
				from = 3;
				t = -1.0 / size;
			}
			else if (size >= 1.1875) {
				from = 2;
				t = (size - 1.5) / (1.0 + 1.5 * size);
			}
			else if (size >= 0.6875) {
				from = 1;
				t = (size - 1.0) / (size + 1.0);
			}
			else if (size >= 0.4375) {
				from = 0;
				t = (2.0 * size - 1.0) / (2.0 + size);
			}
			const double z = t * t;
			const double w = z * z;
			const double odd = z * (3.33333333333329318027e-01 + w * (1.42857142725034663711e-01 + w * (9.09088713343650656196e-02
				+ w * (6.66107313738753120669e-02 + w * (4.97687799461593236017e-02 + w * 1.62858201153657823623e-02)))));
			const double even = w * (-1.99999999998764832476e-01 + w * (-1.11111104054623557880e-01 + w * (-7.69187620504482999495e-02
				+ w * (-5.83357013379057348645e-02 + w * -3.65315727442169155270e-02))));
			const double angle = from < 0 ? t - t * (odd + even) : kHigh[from] - ((t * (odd + even) - kLow[from]) - t);
			return std::signbit(x) ? -angle : angle;
		}

		inline double atan2(const double y, const double x) {
			if (std::isnan(x) || std::isnan(y)) {
				return std::numeric_limits<double>::quiet_NaN();
			}
			double angle = 0.0;
			if (y == 0.0) {
				angle = std::signbit(x) ? kPi : 0.0;
			}
			else if (std::isinf(y)) {
				angle = std::isinf(x) ? (std::signbit(x) ? 0.75 * kPi : 0.25 * kPi) : 0.5 * kPi;
			}
			else {
				angle = x == 0.0 ? 0.5 * kPi : atan(std::fabs(y / x));
				if (x < 0.0) {
					angle = kPi - (angle - kPiLow);
				}
			}
			return std::signbit(y) ? -angle : angle;
		}
	}

	// What a call of <cmath>'s with these comes to: float for floats alone, double for anything else.
	template<class... T>
	using Result = std::conditional_t<(std::is_same_v<T, float> && ...), float, double>;

	template<class T>
	Result<T> sin(const T x) {
		return static_cast<Result<T>>(Detail::sin(static_cast<double>(x)));
	}

	template<class T>
	Result<T> cos(const T x) {
		return static_cast<Result<T>>(Detail::cos(static_cast<double>(x)));
	}

	template<class T>
	Result<T> tan(const T x) {
		return static_cast<Result<T>>(Detail::sin(static_cast<double>(x)) / Detail::cos(static_cast<double>(x)));
	}

	template<class T>
	Result<T> atan(const T x) {
		return static_cast<Result<T>>(Detail::atan(static_cast<double>(x)));
	}

	template<class Y, class X>
	Result<Y, X> atan2(const Y y, const X x) {
		return static_cast<Result<Y, X>>(Detail::atan2(static_cast<double>(y), static_cast<double>(x)));
	}

	template<class T>
	Result<T> asin(const T x) {
		const auto at = static_cast<double>(x);
		return static_cast<Result<T>>(Detail::atan2(at, std::sqrt((1.0 - at) * (1.0 + at))));
	}

	template<class T>
	Result<T> acos(const T x) {
		const auto at = static_cast<double>(x);
		return static_cast<Result<T>>(Detail::atan2(std::sqrt((1.0 - at) * (1.0 + at)), at));
	}

	template<class T>
	Result<T> exp(const T x) {
		return static_cast<Result<T>>(Detail::exp(static_cast<double>(x)));
	}

	template<class T>
	Result<T> log(const T x) {
		return static_cast<Result<T>>(Detail::log(static_cast<double>(x)));
	}

	// Of floats: worked out through the logarithm, a double's power would lose some of its last places.
	inline float pow(const float base, const float to) {
		if (to == 0.f || base == 1.f) {
			return 1.f;
		}
		const bool whole = std::floor(to) == to;
		const bool odd = whole && std::fabs(std::fmod(to, 2.f)) == 1.f;
		if (base == 0.f) {
			const float size = to > 0.f ? 0.f : std::numeric_limits<float>::infinity();
			return odd && std::signbit(base) ? -size : size;
		}
		if (base < 0.f && !whole) {
			return std::numeric_limits<float>::quiet_NaN();
		}
		const auto size = static_cast<float>(Detail::exp(static_cast<double>(to) * Detail::log(std::fabs(static_cast<double>(base)))));
		return base < 0.f && odd ? -size : size;
	}

	template<class A, class B>
		requires(std::is_same_v<A, double> || std::is_same_v<B, double>)
	float pow(A, B) = delete;

	template<class A, class B>
	Result<A, B> hypot(const A a, const B b) {
		const auto x = static_cast<double>(a);
		const auto y = static_cast<double>(b);
		return static_cast<Result<A, B>>(std::sqrt(x * x + y * y));
	}

	template<class A, class B, class C>
	Result<A, B, C> hypot(const A a, const B b, const C c) {
		const auto x = static_cast<double>(a);
		const auto y = static_cast<double>(b);
		const auto z = static_cast<double>(c);
		return static_cast<Result<A, B, C>>(std::sqrt(x * x + y * y + z * z));
	}

	// From `a` to `b` by `t`: `a` at 0, `b` at 1, never back on itself between (as std::lerp, whose rounding is its library's).
	template<class T>
	constexpr T lerp(const T a, const T b, const T t) {
		static_assert(std::is_floating_point_v<T>);
		if ((a <= T{ 0 } && b >= T{ 0 }) || (a >= T{ 0 } && b <= T{ 0 })) {
			return t * b + (T{ 1 } - t) * a;
		}
		if (t == T{ 1 }) {
			return b;
		}
		const T at = static_cast<T>(static_cast<double>(a) + static_cast<double>(t) * static_cast<double>(b - a));
		if ((t > T{ 1 }) == (b > a)) {
			return b > at ? b : at;
		}
		return at > b ? b : at;
	}
}

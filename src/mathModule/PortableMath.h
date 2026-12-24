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
// Of a float each is worked out in double and rounded once: the float nearest the true value but for one in some ten
// millions (Quick, about as fast as the systems' libraries). Of a double, within two of the last place.
//
// A double's series are those of fdlibm (e_exp.c, e_log.c, k_sin.c, k_cos.c, e_rem_pio2.c, s_atan.c):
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

	// The same of floats, faster: the float an exact double, what is left of it past the nearest place of a table small enough
	// for a short series, whose pieces wait for each other as little as can be (Estrin's order: a processor works out several
	// at once). The series go through Chebyshev's points of their stretch, within 1e-15 of the function there. What lies past
	// their reach (endless, no number, too large) is Detail's.
	namespace Quick {
		using Detail::kPi;
		constexpr double kHalfPi = 1.57079632679489655800e+00;
		constexpr double kEndless = std::numeric_limits<double>::infinity();
		// What a double under 2^51 added to it is rounded by to a whole number, its low bits that number.
		constexpr double kShift = 6755399441055744.0;

		// The bits of 2 to each thirty-second, less what the thirty-seconds' own count adds to them; and (2^(r / 32) - 1) / r, r
		// within a half.
		constexpr uint64_t kTwos[] = {
			0x3ff0000000000000ull, 0x3fefd9b0d3158574ull, 0x3fefb5586cf9890full, 0x3fef9301d0125b51ull, 0x3fef72b83c7d517bull, 0x3fef54873168b9aaull,
			0x3fef387a6e756238ull, 0x3fef1e9df51fdee1ull, 0x3fef06fe0a31b715ull, 0x3feef1a7373aa9cbull, 0x3feedea64c123422ull, 0x3feece086061892dull,
			0x3feebfdad5362a27ull, 0x3feeb42b569d4f82ull, 0x3feeab07dd485429ull, 0x3feea47eb03a5585ull, 0x3feea09e667f3bcdull, 0x3fee9f75e8ec5f74ull,
			0x3feea11473eb0187ull, 0x3feea589994cce13ull, 0x3feeace5422aa0dbull, 0x3feeb737b0cdc5e5ull, 0x3feec49182a3f090ull, 0x3feed503b23e255dull,
			0x3feee89f995ad3adull, 0x3feeff76f2fb5e47ull, 0x3fef199bdd85529cull, 0x3fef3720dcef9069ull, 0x3fef5818dcfba487ull, 0x3fef7c97337b9b5full,
			0x3fefa4afa2a490daull, 0x3fefd0765b6e4540ull,
		};
		constexpr double kExp[] = { 0.02166084939249829, 0.0002345961981994449, 1.6938509724285119e-06, 9.172607532092245e-09, 3.9737238568525983e-11 };
		// e to `x`.
		inline float exp(const double x) {
			if (!(std::fabs(x) < 110.0)) {
				return static_cast<float>(Detail::exp(x));
			}
			const double steps = x * 4.61662413084468283841e+01; // 32 / ln 2
			const double shifted = steps + kShift;
			const auto whole = std::bit_cast<uint64_t>(shifted);
			const double r = steps - (shifted - kShift);
			const double r2 = r * r;
			const double two = std::bit_cast<double>(kTwos[whole & 31] + (whole << 47));
			return static_cast<float>(two + two * (r * kExp[0] + r2 * ((kExp[1] + r * kExp[2]) + r2 * (kExp[3] + r * kExp[4]))));
		}

		// A number near the middle of each thirty-second of a doubling, turned over, and the logarithm of what it was turned
		// over from; and (ln(1 + r) - r) / r^2, r within a sixty-fourth.
		struct Logarithm {
			double over;
			double of;
		};
		constexpr Logarithm kLogs[] = {
			{ 1.4222221374511719, -0.35222053398470554 }, { 1.3913040161132812, -0.33024144845196934 }, { 1.3617019653320312, -0.30873536244031663 },
			{ 1.3333330154418945, -0.2876818340331734 }, { 1.3061227798461914, -0.26706303856875346 }, { 1.2799997329711914, -0.2468598693152473 },
			{ 1.2549018859863281, -0.22705739103069952 }, { 1.230769157409668, -0.20763930517359794 }, { 1.2075471878051758, -0.1885911847087111 },
			{ 1.185185432434082, -0.16989924541163243 }, { 1.1636362075805664, -0.1515497640167412 }, { 1.142857551574707, -0.13353175025232733 },
			{ 1.1228065490722656, -0.11583139829252123 }, { 1.1034479141235352, -0.09843974498765252 }, { 1.0847454071044922, -0.0813453116283524 },
			{ 1.066666603088379, -0.06453846153292463 }, { 1.049180030822754, -0.048008936064257844 }, { 1.0322580337524414, -0.031748668512257466 },
			{ 1.0158729553222656, -0.015748297363492616 }, { 1.0, 0.0 }, { 0.9696969985961914, 0.030771628864431744 },
			{ 0.9411764144897461, 0.06062468142108139 }, { 0.9142856597900391, 0.08961221829433369 }, { 0.8888893127441406, 0.11778255881933894 },
			{ 0.8648653030395508, 0.14518150320514564 }, { 0.8421049118041992, 0.1718506741592597 }, { 0.8205127716064453, 0.19782580293456642 },
			{ 0.8000001907348633, 0.22314331289565909 }, { 0.7804880142211914, 0.24783589568371575 }, { 0.7619047164916992, 0.2719337750882883 },
			{ 0.7441864013671875, 0.2954637360567914 }, { 0.7272729873657227, 0.3184533734907299 },
		};
		constexpr double kLog[] = { -0.5, 0.33333333333351023, -0.2500000000001592, 0.1999999942032225, -0.16666666144953557, 0.1429046265012278, -0.1250427354773067 };
		// Of a float over nothing and not endless; in double.
		inline double log(const double x) {
			constexpr uint64_t kFirst = 0x3FE6400000000000ull; // the first of the table's: 0.6953125
			const auto bits = std::bit_cast<uint64_t>(x);
			const uint64_t past = bits - kFirst;
			const Logarithm& place = kLogs[(past >> 47) & 31];
			const auto twos = static_cast<double>(static_cast<int64_t>(past) >> 52);
			// To the bit: a float's 24 by the table's 21.
			const double r = std::bit_cast<double>(bits - (past & 0xFFF0000000000000ull)) * place.over - 1.0;
			const double r2 = r * r;
			const double series = (kLog[0] + r * kLog[1]) + r2 * ((kLog[2] + r * kLog[3]) + r2 * ((kLog[4] + r * kLog[5]) + r2 * kLog[6]));
			return (twos * 6.93147180559945286227e-01 + place.of) + (r + r2 * series);
		}

		// An angle under kWidest less the nearest whole number of quarter turns, of which the last two bits count.
		constexpr float kWidest = 1e6f;
		struct Angle {
			double r;
			uint64_t quarter;
		};
		inline Angle angle(const double x) {
			const double shifted = x * 6.36619772367581382433e-01 + kShift;
			const double quarters = shifted - kShift;
			return { (x - quarters * 1.57079632673412561417e+00) - quarters * 6.07710050650619224932e-11, std::bit_cast<uint64_t>(shifted) };
		}

		// (sin r - r) / r^3 and (cos r - 1 + r^2 / 2) / r^4 by r^2, r within an eighth of a turn.
		constexpr double kSine[] = { -0.16666666666666666, 0.008333333333330936, -0.00019841269836740532, 2.7557316093198404e-06, -2.5051129896450185e-08, 1.5917988979397435e-10 };
		constexpr double kCosine[] = { 0.041666666666666664, -0.0013888888888887389, 2.48015872987544e-05, -2.755731726587808e-07, 2.087614504941318e-09, -1.1382544645349108e-11 };
		inline double sine(const double r) {
			const double z = r * r;
			const double z2 = z * z;
			return r + r * z * ((kSine[0] + z * kSine[1]) + z2 * ((kSine[2] + z * kSine[3]) + z2 * (kSine[4] + z * kSine[5])));
		}
		inline double cosine(const double r) {
			const double z = r * r;
			const double z2 = z * z;
			return (1.0 - 0.5 * z) + z2 * ((kCosine[0] + z * kCosine[1]) + z2 * ((kCosine[2] + z * kCosine[3]) + z2 * (kCosine[4] + z * kCosine[5])));
		}
		// An angle of no whole quarter turn, as most are: itself what is left of it.
		constexpr float kEighth = 0.785398f;
		// What the sine is times in each quarter; the cosine, in the one before.
		constexpr double kSigns[] = { 1.0, 1.0, -1.0, -1.0, 1.0 };

		// (asin s - s) / s^3 by s^2, s up to a half.
		constexpr double kArcsine[] = {
			0.1666666666666665, 0.07500000000020764, 0.044642857103423646, 0.03038194736709848,
			0.02237204763174451, 0.017355259955786323, 0.013929652902326633, 0.011875494382636922,
			0.0078029494773533175, 0.01603551434914882, -0.010749050339697808, 0.028169218060881414,
		};
		inline double arcsine(const double s, const double z) {
			const double z2 = z * z;
			const double z4 = z2 * z2;
			const double first = (kArcsine[0] + z * kArcsine[1]) + z2 * (kArcsine[2] + z * kArcsine[3]);
			const double second = (kArcsine[4] + z * kArcsine[5]) + z2 * (kArcsine[6] + z * kArcsine[7]);
			const double third = (kArcsine[8] + z * kArcsine[9]) + z2 * (kArcsine[10] + z * kArcsine[11]);
			return s + s * z * (first + z4 * (second + z4 * third));
		}
		// Past a half, by the angle's half: asin x = a quarter turn - 2 asin sqrt((1 - x) / 2).
		inline double asin(const double x) {
			const double size = std::fabs(x);
			if (size <= 0.5) {
				return arcsine(x, x * x);
			}
			const double z = 0.5 * (1.0 - size);
			const double angle = kHalfPi - 2.0 * arcsine(std::sqrt(z), z);
			return x < 0.0 ? -angle : angle;
		}
		inline double acos(const double x) {
			if (std::fabs(x) <= 0.5) {
				return kHalfPi - arcsine(x, x * x);
			}
			const double z = 0.5 * (1.0 - std::fabs(x));
			const double angle = 2.0 * arcsine(std::sqrt(z), z);
			return x < 0.0 ? kPi - angle : angle;
		}

		// The angles whose tangents are the sixteenths, and (atan r - r) / r^3 by r^2, r within a thirty-second.
		constexpr double kArctangents[] = {
			0.0, 0.06241880999595735, 0.12435499454676144, 0.18534794999569476, 0.24497866312686414, 0.3028848683749714,
			0.35877067027057225, 0.4124104415973873, 0.4636476090008061, 0.5123894603107377, 0.5585993153435624, 0.6022873461349642,
			0.6435011087932844, 0.6823165548747481, 0.7188299996216245, 0.7531512809621944, 0.7853981633974483,
		};
		constexpr double kArctangent[] = { -0.33333333333333265, 0.19999999997757525, -0.14285703027769284, 0.11093021283167893 };
		// The angle whose tangent is `a` over `b`, two floats over nothing and not endless: its own less the nearest sixteenth's.
		inline double atan(const double a, const double b) {
			const bool steep = a > b;
			const double low = steep ? b : a;
			const double high = steep ? a : b;
			const double shifted = low / high * 16.0 + kShift;
			const double sixteenths = (shifted - kShift) * 0.0625;
			const double r = (low - sixteenths * high) / (high + sixteenths * low);
			const double z = r * r;
			const double angle = kArctangents[std::bit_cast<uint64_t>(shifted) & 31]
				+ (r + r * z * ((kArctangent[0] + z * kArctangent[1]) + z * z * (kArctangent[2] + z * kArctangent[3])));
			return steep ? kHalfPi - angle : angle;
		}
	}

	// What a call of <cmath>'s with these comes to: float for floats alone, double for anything else.
	template<class... T>
	using Result = std::conditional_t<(std::is_same_v<T, float> && ...), float, double>;

	template<class T>
	Result<T> sin(const T x) {
		if constexpr (std::is_same_v<T, float>) {
			if (std::fabs(x) < Quick::kEighth) {
				return static_cast<float>(Quick::sine(x));
			}
			if (std::fabs(x) < Quick::kWidest) {
				const auto at = Quick::angle(x);
				return static_cast<float>(Quick::kSigns[at.quarter & 3] * ((at.quarter & 1) ? Quick::cosine(at.r) : Quick::sine(at.r)));
			}
		}
		return static_cast<Result<T>>(Detail::sin(static_cast<double>(x)));
	}

	template<class T>
	Result<T> cos(const T x) {
		if constexpr (std::is_same_v<T, float>) {
			if (std::fabs(x) < Quick::kEighth) {
				return static_cast<float>(Quick::cosine(x));
			}
			if (std::fabs(x) < Quick::kWidest) {
				const auto at = Quick::angle(x);
				return static_cast<float>(Quick::kSigns[(at.quarter & 3) + 1] * ((at.quarter & 1) ? Quick::sine(at.r) : Quick::cosine(at.r)));
			}
		}
		return static_cast<Result<T>>(Detail::cos(static_cast<double>(x)));
	}

	// Both of one angle, to the bit what sin and cos give, for little more than one of them.
	template<class T>
	struct SineCosine {
		T sin;
		T cos;
	};
	template<class T>
	SineCosine<Result<T>> sinCos(const T x) {
		if constexpr (std::is_same_v<T, float>) {
			if (std::fabs(x) < Quick::kEighth) {
				return { static_cast<float>(Quick::sine(x)), static_cast<float>(Quick::cosine(x)) };
			}
			if (std::fabs(x) < Quick::kWidest) {
				const auto at = Quick::angle(x);
				const double sine = Quick::sine(at.r);
				const double cosine = Quick::cosine(at.r);
				const double forSine = Quick::kSigns[at.quarter & 3];
				const double forCosine = Quick::kSigns[(at.quarter & 3) + 1];
				if (at.quarter & 1) {
					return { static_cast<float>(forSine * cosine), static_cast<float>(forCosine * sine) };
				}
				return { static_cast<float>(forSine * sine), static_cast<float>(forCosine * cosine) };
			}
		}
		return { sin(x), cos(x) };
	}

	template<class T>
	Result<T> tan(const T x) {
		if constexpr (std::is_same_v<T, float>) {
			if (std::fabs(x) < Quick::kEighth) {
				return static_cast<float>(Quick::sine(x) / Quick::cosine(x));
			}
			if (std::fabs(x) < Quick::kWidest) {
				const auto at = Quick::angle(x);
				const double sine = Quick::sine(at.r);
				const double cosine = Quick::cosine(at.r);
				return static_cast<float>((at.quarter & 1) ? -cosine / sine : sine / cosine);
			}
		}
		return static_cast<Result<T>>(Detail::sin(static_cast<double>(x)) / Detail::cos(static_cast<double>(x)));
	}

	template<class T>
	Result<T> atan(const T x) {
		if constexpr (std::is_same_v<T, float>) {
			if (const double size = std::fabs(static_cast<double>(x)); size > 0.0 && size < Quick::kEndless) {
				const double angle = Quick::atan(size, 1.0);
				return static_cast<float>(x < 0.f ? -angle : angle);
			}
		}
		return static_cast<Result<T>>(Detail::atan(static_cast<double>(x)));
	}

	template<class Y, class X>
	Result<Y, X> atan2(const Y y, const X x) {
		if constexpr (std::is_same_v<Result<Y, X>, float>) {
			const double up = std::fabs(static_cast<double>(y));
			const double along = std::fabs(static_cast<double>(x));
			if (up > 0.0 && along > 0.0 && up < Quick::kEndless && along < Quick::kEndless) {
				const double steep = Quick::atan(up, along);
				const double angle = x < 0.f ? Detail::kPi - steep : steep;
				return static_cast<float>(y < 0.f ? -angle : angle);
			}
		}
		return static_cast<Result<Y, X>>(Detail::atan2(static_cast<double>(y), static_cast<double>(x)));
	}

	template<class T>
	Result<T> asin(const T x) {
		const auto at = static_cast<double>(x);
		if constexpr (std::is_same_v<T, float>) {
			return static_cast<float>(Quick::asin(at));
		}
		else {
			return Detail::atan2(at, std::sqrt((1.0 - at) * (1.0 + at)));
		}
	}

	template<class T>
	Result<T> acos(const T x) {
		const auto at = static_cast<double>(x);
		if constexpr (std::is_same_v<T, float>) {
			return static_cast<float>(Quick::acos(at));
		}
		else {
			return Detail::atan2(std::sqrt((1.0 - at) * (1.0 + at)), at);
		}
	}

	template<class T>
	Result<T> exp(const T x) {
		if constexpr (std::is_same_v<T, float>) {
			return Quick::exp(static_cast<double>(x));
		}
		else {
			return Detail::exp(static_cast<double>(x));
		}
	}

	template<class T>
	Result<T> log(const T x) {
		if constexpr (std::is_same_v<T, float>) {
			if (x > 0.f && static_cast<double>(x) < Quick::kEndless) {
				return static_cast<float>(Quick::log(static_cast<double>(x)));
			}
		}
		return static_cast<Result<T>>(Detail::log(static_cast<double>(x)));
	}

	// Of floats: worked out through the logarithm, a double's power would lose some of its last places.
	inline float pow(const float base, const float to) {
		if (to == 0.f || base == 1.f) {
			return 1.f;
		}
		if (base > 0.f && static_cast<double>(base) < Quick::kEndless) {
			return Quick::exp(static_cast<double>(to) * Quick::log(static_cast<double>(base)));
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

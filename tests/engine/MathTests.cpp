#include <cmath>
#include <map>

#include <gtest/gtest.h>

#include "mathModule/Angles.h"
#include "mathModule/Easing.h"
#include "mathModule/JoltConversions.h"
#include "mathModule/Forward.h"
#include "mathModule/Geometry.h"
#include "mathModule/Projection.h"
#include "mathModule/ShaderNoise.h"
#include "mathModule/Smooth.h"
#include "mathModule/Turning.h"
#include "mathModule/Utils.h"
#include "assetsModule/modelModule/BoundingVolume.h"

// Pure math: no engine state, checked by invariants and hand-computed values rather than another library.
namespace SFE::MathTests {
	using namespace SFE::Math;

	constexpr float kEps = 1e-4f;

	template <typename T, size_t N>
	void expectNear(const Vector<T, N>& actual, const Vector<T, N>& expected, T eps = static_cast<T>(kEps)) {
		for (size_t i = 0; i < N; ++i) {
			EXPECT_NEAR(actual[i], expected[i], eps) << "component " << i;
		}
	}

	template <typename T, size_t R, size_t C>
	void expectNear(const Matrix<T, R, C>& actual, const Matrix<T, R, C>& expected, T eps = static_cast<T>(kEps)) {
		for (size_t c = 0; c < C; ++c) {
			for (size_t r = 0; r < R; ++r) {
				EXPECT_NEAR(actual[c][r], expected[c][r], eps) << "column " << c << " row " << r;
			}
		}
	}

	// q and -q are the same rotation
	template <typename T>
	void expectSameRotation(const Quaternion<T>& a, const Quaternion<T>& b, T eps = static_cast<T>(kEps)) {
		const T d = a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z;
		EXPECT_NEAR(std::abs(d), T{1}, eps);
	}

	template <typename T>
	Quaternion<T> axisAngle(const Vector<T, 3>& axis, T angle) {
		return Quaternion<T>::fromAxisAngle(axis, angle);
	}

	const Mat4 kTrs = translate(Mat4{1.f}, Vec3{1.f, -2.f, 3.f}) * axisAngle(Vec3{1.f, 2.f, 3.f}, 0.7f).toMat4() * scale(Mat4{1.f}, Vec3{2.f, 0.5f, 3.f});

	// A thing that eases after another gets as near to it in one step of a time as in many: the frames' length moves nothing.
	TEST(MathEasing, TheSameWayHoweverTheTimeIsCut) {
		const float whole = Math::eased(4.f, 0.5f);
		float left = 1.f;
		for (int i = 0; i < 50; ++i) {
			left *= 1.f - Math::eased(4.f, 0.01f);
		}
		EXPECT_NEAR(1.f - left, whole, 1e-5f);
		EXPECT_NEAR(whole, 0.8646647f, 1e-6f);
		EXPECT_EQ(Math::eased(4.f, 0.f), 0.f);
		EXPECT_EQ(Math::eased(4.f, -1.f), 0.f) << "a step back in time moved it away";
		EXPECT_EQ(Math::eased(4.f, 1e6f), 1.f) << "it went past";
	}

	TEST(MathAngles, DegreesAndRadiansThereAndBack) {
		EXPECT_EQ(kPi, pi<float>());
		EXPECT_FLOAT_EQ(kTwoPi, 2.f * kPi);
		EXPECT_FLOAT_EQ(180.f * kToRadians, kPi);
		EXPECT_FLOAT_EQ(kPi * kToDegrees, 180.f);
		EXPECT_EQ(kToRadians, radians(1.f));
		EXPECT_EQ(kToDegrees, degrees(1.f));
	}

	TEST(MathAngles, BetweenTwoHeadingsTheShortWayRound) {
		EXPECT_FLOAT_EQ(degreesBetween(10.f, 30.f), 20.f);
		EXPECT_FLOAT_EQ(degreesBetween(350.f, 10.f), 20.f);
		EXPECT_FLOAT_EQ(degreesBetween(10.f, 350.f), -20.f);
		EXPECT_FLOAT_EQ(degreesBetween(-170.f, 1000.f), 90.f) << "however many times round";
		EXPECT_FLOAT_EQ(degreesBetween(720.f, 0.f), 0.f);
	}

	TEST(MathSmooth, RisesFromStillToStill) {
		EXPECT_EQ(smooth(-1.f), 0.f);
		EXPECT_EQ(smooth(0.f), 0.f);
		EXPECT_EQ(smooth(0.5f), 0.5f);
		EXPECT_EQ(smooth(1.f), 1.f);
		EXPECT_EQ(smooth(3.f), 1.f);
		EXPECT_FLOAT_EQ(smooth(0.25f), 0.15625f);
		// Between two ends, and falling where the second is the lower.
		EXPECT_FLOAT_EQ(smooth(2.f, 6.f, 3.f), 0.15625f);
		EXPECT_EQ(smooth(2.f, 6.f, 9.f), 1.f);
		EXPECT_FLOAT_EQ(smooth(6.f, 2.f, 3.f), 1.f - 0.15625f);
		EXPECT_EQ(smooth(6.f, 2.f, 9.f), 0.f);
	}

	// A thing turned to face `yaw`: what is ahead of it (+z) goes to (sin, 0, cos), alike by its frame, its turn and the two
	// that turn a way alone.
	TEST(MathTurning, UprightFacesTheWayItsYawSays) {
		const float yaw = 30.f * kToRadians;
		expectNear(wayAt(yaw), Vec3{ 0.5f, 0.f, 0.8660254f });
		expectNear(turnedUpright({ 0.f, 2.f, 1.f }, yaw), Vec3{ 0.5f, 2.f, 0.8660254f });
		expectNear(turnedUpright({ 1.f, 0.f, 0.f }, yaw), Vec3{ 0.8660254f, 0.f, -0.5f });
		expectNear(uprightTurn(yaw).rotateVector({ 1.f, 2.f, 3.f }), turnedUpright({ 1.f, 2.f, 3.f }, yaw));
		expectNear(uprightAt({ 4.f, 5.f, 6.f }, yaw) * Vec3{ 1.f, 2.f, 3.f }, Vec3{ 4.f, 5.f, 6.f } + turnedUpright({ 1.f, 2.f, 3.f }, yaw));
	}

	TEST(MathTurning, RoundAnAxisThroughAPointThePointStays) {
		const Vec3 hinge{ 2.f, 1.f, 0.f };
		const auto turn = turnedRound(hinge, { 0.f, 1.f, 0.f }, kPi * 0.5f);
		expectNear(turn * hinge, hinge);
		expectNear(turn * Vec3{ 2.f, 1.f, 3.f }, Vec3{ 5.f, 1.f, 0.f });
	}

	// The numbers of sfe.glsl's noise, worked out apart from this code: both must have them, as what the ground is on the
	// CPU is what the shader draws.
	TEST(MathShaderNoise, IsTheShaders) {
		EXPECT_EQ(ShaderNoise::cellHash(0, 0), 3362164599u);
		EXPECT_EQ(ShaderNoise::cellHash(3, -7), 502370801u);
		EXPECT_FLOAT_EQ(ShaderNoise::cornerValue(3, -7), static_cast<float>(502370801u >> 8u) / 16777216.f);
		EXPECT_NEAR(ShaderNoise::valueNoise(2.25f, -1.5f), 0.38881499f, 1e-6f);
		EXPECT_EQ(ShaderNoise::valueNoise(3.f, -7.f), ShaderNoise::cornerValue(3, -7));
		EXPECT_NEAR(ShaderNoise::fbm(12.5f, -3.25f, 3), 0.54088470f, 2e-5f);
		EXPECT_FLOAT_EQ(ShaderNoise::hash12(1.5f, -2.25f), 0.69816899f);
	}

	// The physics' vectors and turns are the engine's, there and back; a bone's matrix that scales gives its turn alone.
	TEST(MathJolt, ThereAndBack) {
		const Math::Vec3 v{ 1.f, -2.f, 3.f };
		EXPECT_TRUE(Math::ofJolt(Math::joltOf(v)) == v);
		EXPECT_TRUE(Math::ofJoltPoint(Math::joltPointOf(v)) == v);
		const auto turn = Math::Quaternion<float>::fromAxisAngle({ 0.f, 1.f, 0.f }, Math::radians(90.f));
		const auto back = Math::ofJolt(Math::joltOf(turn));
		EXPECT_EQ(back.w, turn.w);
		EXPECT_EQ(back.y, turn.y);
		const auto along = turn.rotateVector({ 0.f, 0.f, 1.f });
		const auto same = Math::ofJolt(Math::joltOf(turn) * JPH::Vec3::sAxisZ());
		EXPECT_NEAR(Math::length(along - same), 0.f, 1e-5f);
		const auto scaled = Math::scale(turn.toMat4(), Math::Vec3{ 2.f, 3.f, 0.5f });
		EXPECT_NEAR(Math::length(Math::ofJolt(Math::joltTurnOf(scaled) * JPH::Vec3::sAxisZ()) - along), 0.f, 1e-5f);
	}

	TEST(MathVector, Arithmetic) {
		Vec3 a{1.f, 2.f, 3.f};
		const Vec3 b{4.f, 5.f, 6.f};
		expectNear(a + b, {5.f, 7.f, 9.f});
		expectNear(a - b, {-3.f, -3.f, -3.f});
		expectNear(a * b, {4.f, 10.f, 18.f});
		expectNear(b / a, {4.f, 2.5f, 2.f});
		expectNear(a * 2.f, {2.f, 4.f, 6.f});
		expectNear(-a, {-1.f, -2.f, -3.f});
		EXPECT_FLOAT_EQ(dot(a, b), 32.f);
		expectNear(cross(Vec3{1.f, 0.f, 0.f}, Vec3{0.f, 1.f, 0.f}), {0.f, 0.f, 1.f});
		EXPECT_FLOAT_EQ(length(Vec3{3.f, 4.f, 0.f}), 5.f);
		EXPECT_FLOAT_EQ(distance(a, b), std::sqrt(27.f));
	}

	TEST(MathVector, CompoundAssignmentReturnsTheVector) {
		Vec3 a{1.f};
		EXPECT_EQ(&(a += Vec3{1.f}), &a);
		EXPECT_EQ(&(a *= 2.f), &a);
		(a -= 1.f) /= 3.f;
		expectNear(a, {1.f, 1.f, 1.f});
	}

	TEST(MathVector, NormalizeZeroStaysZero) {
		expectNear(normalize(Vec3{}), Vec3{});
		expectNear(normalize(Vec3{0.f, 3.f, 4.f}), {0.f, 0.6f, 0.8f});
	}

	TEST(MathVector, ConversionsKeepComponents) {
		const Vec4 v4{Vec3{1.f, 2.f, 3.f}, 4};
		expectNear(v4, {1.f, 2.f, 3.f, 4.f});
		expectNear(Vec3{v4}, {1.f, 2.f, 3.f});
		expectNear(v4.xyz, {1.f, 2.f, 3.f});
		expectNear(Vec2{DVec3{1.5, 2.5, 3.5}}, {1.5f, 2.5f});
		EXPECT_EQ((IVec2{Vec2{1.9f, -1.9f}}), (IVec2{1, -1}));
	}

	TEST(MathVector, EqualityIsExact) {
		EXPECT_TRUE((Vec3{1.f, 2.f, 3.f}) == (Vec3{1.f, 2.f, 3.f}));
		EXPECT_FALSE((Vec3{1.f, 2.f, 3.f}) == (Vec3{1.f, 2.f, std::nextafter(3.f, 4.f)}));
		EXPECT_TRUE((Vec2{0.f, -0.f}) == (Vec2{-0.f, 0.f}));
		EXPECT_TRUE(Mat4{1.f} == Mat4{1.f});
		EXPECT_TRUE(kTrs != inverse(kTrs));
	}

	TEST(MathVector, ComponentMinMax) {
		expectNear(componentMin(Vec3{1.f, 5.f, -2.f}, Vec3{3.f, 0.f, -1.f}), {1.f, 0.f, -2.f});
		expectNear(componentMax(Vec3{1.f, 5.f, -2.f}, Vec3{3.f, 0.f, -1.f}), {3.f, 5.f, -1.f});
	}

	TEST(MathVector, OrderingIsStrictAndConsistent) {
		const IVec3 a{1, 5, 0};
		const IVec3 b{2, 0, 0};
		EXPECT_TRUE(a < b);
		EXPECT_TRUE(b > a);
		EXPECT_FALSE(a > b);
		EXPECT_FALSE(a < a);
		EXPECT_FALSE(a > a);
		EXPECT_TRUE((IVec3{1, 2, 3}) < (IVec3{1, 2, 4}));

		std::map<IVec3, int> keyed{{a, 1}, {b, 2}, {IVec3{1, 5, 1}, 3}};
		EXPECT_EQ(keyed.size(), 3u);
		EXPECT_EQ(keyed.begin()->second, 1);
	}

	TEST(MathVector, RotateAroundAxis) {
		expectNear(rotate(Vec3{1.f, 0.f, 0.f}, pi<float>() / 2, Vec3{0.f, 0.f, 1.f}), {0.f, 1.f, 0.f});
		const Vec3 axis = normalize(Vec3{1.f, 1.f, 1.f});
		// a third of a turn around the diagonal cycles the basis
		expectNear(rotate(Vec3{1.f, 0.f, 0.f}, twoPi<float>() / 3, axis), {0.f, 1.f, 0.f});
	}

	TEST(MathScalar, AngleConversions) {
		static_assert(pi<double>() > 3.14159 && pi<double>() < 3.1416);
		static_assert(radians(180.0) - pi<double>() < 1e-12 && pi<double>() - radians(180.0) < 1e-12);
		EXPECT_NEAR(degrees(radians(37.f)), 37.f, kEps);
		expectNear(degrees(Vec3{pi<float>()}), Vec3{180.f});
	}

	TEST(MathMatrix, MultiplySquareMatchesDefinition) {
		const Mat4 a = kTrs;
		const Mat4 b = perspectiveRH_NO(1.f, 1.5f, 0.1f, 100.f);
		const Mat4 product = a * b;
		for (size_t c = 0; c < 4; ++c) {
			for (size_t r = 0; r < 4; ++r) {
				float expected = 0.f;
				for (size_t k = 0; k < 4; ++k) {
					expected += a[k][r] * b[c][k];
				}
				EXPECT_NEAR(product[c][r], expected, kEps);
			}
		}
		expectNear(Mat4{1.f} * a, a);
		expectNear(Mat3{a} * Mat3{1.f}, Mat3{a});
	}

	TEST(MathMatrix, NonSquareMultiplyAndTranspose) {
		// 2 rows x 3 columns, stored by column
		const Matrix<float, 2, 3> a{{Vec2{1.f, 4.f}, Vec2{2.f, 5.f}, Vec2{3.f, 6.f}}};
		const Matrix<float, 3, 2> b = transpose(a);
		expectNear(b[0], Vec3{1.f, 2.f, 3.f});
		expectNear(b[1], Vec3{4.f, 5.f, 6.f});

		const Matrix<float, 2, 2> ab = a * b;
		expectNear(ab[0], Vec2{14.f, 32.f});
		expectNear(ab[1], Vec2{32.f, 77.f});

		const Matrix<float, 3, 3> ba = b * a;
		expectNear(ba[0], Vec3{17.f, 22.f, 27.f});
		expectNear(ba[2], Vec3{27.f, 36.f, 45.f});

		expectNear(a * Vec3{1.f, 0.f, -1.f}, Vec2{-2.f, -2.f});
	}

	TEST(MathMatrix, InverseUndoesTheMatrix) {
		expectNear(inverse(kTrs) * kTrs, Mat4{1.f});
		expectNear(kTrs * inverse(kTrs), Mat4{1.f});

		const Mat4 projection = perspectiveRH_NO(1.f, 1.5f, 0.1f, 100.f);
		expectNear(inverse(projection) * projection, Mat4{1.f});

		const DMat3 m{DVec3{2., 0., 1.}, DVec3{1., 3., 0.}, DVec3{0., 1., 4.}};
		expectNear(inverse(m) * m, DMat3{1.}, 1e-9);
	}

	TEST(MathMatrix, InverseAffineMatchesFullInverse) {
		expectNear(inverseAffine(kTrs), inverse(kTrs));
		expectNear(inverseAffine(kTrs) * kTrs, Mat4{1.f});
	}

	TEST(MathMatrix, TransformsPoints) {
		const Vec3 p{1.f, 0.f, 0.f};
		expectNear(translate(Mat4{1.f}, Vec3{1.f, 2.f, 3.f}) * p, {2.f, 2.f, 3.f});
		expectNear(scale(Mat4{1.f}, Vec3{2.f, 3.f, 4.f}) * Vec3{1.f}, {2.f, 3.f, 4.f});
		expectNear(rotate(Mat4{1.f}, pi<float>() / 2, Vec3{0.f, 0.f, 1.f}) * p, {0.f, 1.f, 0.f});
		// Mat4 * Vec3 treats it as a point, Mat4 * Vec4 honours w
		expectNear(kTrs * p, Vec3{kTrs * Vec4{p, 1.f}});
		expectNear(Vec3{kTrs * Vec4{p, 0.f}} + Vec3{kTrs[3]}, kTrs * p);
	}

	TEST(MathMatrix, Transforms2DMatch3D) {
		const Mat3 m2 = scale(rotate(translate(Mat3{1.f}, Vec2{3.f, -1.f}), 0.6f), Vec2{2.f, 0.5f});
		const Mat4 m3 = scale(rotate(translate(Mat4{1.f}, Vec3{3.f, -1.f, 0.f}), 0.6f, Vec3{0.f, 0.f, 1.f}), Vec3{2.f, 0.5f, 1.f});
		const Vec2 p{0.3f, -0.7f};
		expectNear(m2 * p, Vec2{m3 * Vec3{p, 0.f}});
		expectNear(rotate(Mat3{1.f}, pi<float>() / 2) * Vec2{1.f, 0.f}, Vec2{0.f, 1.f});
	}

	TEST(MathMatrix, ProjectionsMapNearAndFar) {
		const float n = 0.5f;
		const float f = 50.f;
		const auto depth = [](const Mat4& projection, float viewZ) {
			const Vec4 clip = projection * Vec4{0.f, 0.f, viewZ, 1.f};
			return clip.z / clip.w;
		};
		const Mat4 perspectiveNO = perspectiveRH_NO(1.f, 1.f, n, f);
		EXPECT_NEAR(depth(perspectiveNO, -n), -1.f, kEps);
		EXPECT_NEAR(depth(perspectiveNO, -f), 1.f, kEps);
		const Mat4 perspectiveZO = perspectiveRH_ZO(1.f, 1.f, n, f);
		EXPECT_NEAR(depth(perspectiveZO, -n), 0.f, kEps);
		EXPECT_NEAR(depth(perspectiveZO, -f), 1.f, kEps);
		EXPECT_NEAR(depth(orthoRH_NO(-1.f, 1.f, -1.f, 1.f, n, f), -f), 1.f, kEps);
		EXPECT_NEAR(depth(orthoRH_ZO(-1.f, 1.f, -1.f, 1.f, n, f), -n), 0.f, kEps);
	}

	TEST(MathQuaternion, MatrixMatchesAxisAngle) {
		const Vec3 axis{1.f, 2.f, 3.f};
		const Quat q = axisAngle(axis, 0.7f);
		expectNear(q.toMat4(), rotate(Mat4{1.f}, 0.7f, axis));
		expectNear(q.toMat4()[3], Vec4{0.f, 0.f, 0.f, 1.f});
		expectNear(Mat3{q.toMat4()}, q.toRotateMatrix3());
	}

	TEST(MathQuaternion, RotateVectorMatchesMatrix) {
		const Quat q = axisAngle(Vec3{-1.f, 0.5f, 2.f}, 2.3f);
		const Vec3 v{0.3f, -4.f, 1.5f};
		expectNear(q.rotateVector(v), q.toRotateMatrix3() * v);
		expectNear(q.globalToLocal(q.rotateVector(v)), v);

		const Quat r = axisAngle(Vec3{0.f, 1.f, 0.f}, -1.1f);
		expectNear((q * r).rotateVector(v), q.rotateVector(r.rotateVector(v)));
	}

	TEST(MathQuaternion, MatrixRoundTripsInEveryBranch) {
		// small angle hits the trace branch; half turns hit the largest-diagonal branches
		const Vec3 axes[] = {{1.f, 2.f, 3.f}, {1.f, 0.1f, 0.2f}, {0.1f, 1.f, 0.2f}, {0.1f, 0.2f, 1.f}};
		for (const auto& axis : axes) {
			for (float angle : {0.4f, 3.0f}) {
				const Quat q = axisAngle(axis, angle);
				expectSameRotation(Quat::fromMatrix(q.toRotateMatrix3()), q);
			}
		}
	}

	TEST(MathQuaternion, EulerRoundTrip) {
		const Vec3 radiansIn{0.3f, -0.8f, 1.2f};
		const Quat q = Quat::fromEuler(radiansIn);
		expectNear(q.toEuler(), radiansIn);
		expectSameRotation(Quat::fromEulerDegrees(degrees(radiansIn)), q);

		// X, then Y, then Z
		const Quat composed = axisAngle(Vec3{0.f, 0.f, 1.f}, radiansIn.z) * axisAngle(Vec3{0.f, 1.f, 0.f}, radiansIn.y) * axisAngle(Vec3{1.f, 0.f, 0.f}, radiansIn.x);
		expectSameRotation(q, composed);
	}

	TEST(MathQuaternion, EulerAtGimbalLockIsFinite) {
		const Quat q = axisAngle(Vec3{0.f, 1.f, 0.f}, pi<float>() / 2);
		const Vec3 euler = q.toEuler();
		EXPECT_TRUE(std::isfinite(euler.x) && std::isfinite(euler.y) && std::isfinite(euler.z));
		EXPECT_NEAR(euler.y, pi<float>() / 2, 1e-3f);
	}

	// Turned a quarter about y, or next to it, a turn comes back from its angles as it was: near there x and z are told only
	// together, and each by itself is rounding.
	TEST(MathQuaternion, EulerKeepsTheTurnAtGimbalLock) {
		for (const float side : {1.f, -1.f}) {
			for (const float off : {0.f, 1e-7f, 1e-6f, 1e-5f, 1e-4f, 1e-3f, 1e-2f}) {
				for (const float about : {0.f, 0.4f, -2.8f, 3.1f}) {
					for (const float shake : {0.f, 3e-8f, -3e-8f, 1e-6f}) {
						Quat q = axisAngle(Vec3{0.f, 0.f, 1.f}, 0.7f * about) * axisAngle(Vec3{0.f, 1.f, 0.f}, side * (pi<float>() / 2 - off)) * axisAngle(Vec3{1.f, 0.f, 0.f}, about);
						q.x += shake;
						q.z -= 0.5f * shake;
						q.normalize();
						const Quat back = Quat::fromEuler(q.toEuler());
						const float same = std::abs(q.w * back.w + q.x * back.x + q.y * back.y + q.z * back.z);
						EXPECT_NEAR(same, 1.f, 1e-5f) << side << " " << off << " " << about << " " << shake;
					}
				}
			}
		}
	}

	TEST(MathQuaternion, FromToRotation) {
		const Vec3 from = normalize(Vec3{1.f, 2.f, -1.f});
		const Vec3 to = normalize(Vec3{-3.f, 0.5f, 2.f});
		expectNear(Quat::fromTo(from, to).rotateVector(from), to);
		expectSameRotation(Quat::fromTo(from, from), Quat{});

		const Quat halfTurn = Quat::fromTo(from, -from);
		EXPECT_NEAR(halfTurn.magnitude(), 1.f, kEps);
		expectNear(halfTurn.rotateVector(from), -from);
	}

	TEST(MathQuaternion, Slerp) {
		const Quat a = axisAngle(Vec3{0.f, 0.f, 1.f}, 0.2f);
		const Quat b = axisAngle(Vec3{0.f, 0.f, 1.f}, 1.4f);
		expectSameRotation(slerp(a, b, 0.f), a);
		expectSameRotation(slerp(a, b, 1.f), b);
		expectSameRotation(slerp(a, b, 0.5f), axisAngle(Vec3{0.f, 0.f, 1.f}, 0.8f));

		// takes the short way even when b is stored negated
		const Quat negated{-b.w, -b.x, -b.y, -b.z};
		expectSameRotation(slerp(a, negated, 0.5f), axisAngle(Vec3{0.f, 0.f, 1.f}, 0.8f));

		const Quaternion<double> da{1., 0., 0., 0.};
		const Quaternion<double> db = axisAngle(DVec3{1., 0., 0.}, 1.);
		expectSameRotation(slerp(da, db, 0.5), axisAngle(DVec3{1., 0., 0.}, 0.5), 1e-9);
	}

	TEST(MathQuaternion, AxisAngleRoundTrip) {
		const Quat q = axisAngle(Vec3{0.f, 3.f, 4.f}, 1.f);
		expectNear(q.getAxis(), {0.f, 0.6f, 0.8f});
		EXPECT_NEAR(q.getAngle(), 1.f, kEps);
		EXPECT_NEAR(Quat{}.getAngle(), 0.f, kEps);
	}

	TEST(MathGeometry, LinePlaneIntersection) {
		const Ray ray{{0.f, 5.f, 0.f}, {0.f, -1.f, 0.f}};
		expectNear(*intersectLinePlane(ray, Vec3{3.f, 1.f, 7.f}, Vec3{0.f, 1.f, 0.f}), {0.f, 1.f, 0.f});
		// a line, so a plane behind the origin is found too
		expectNear(*intersectLinePlane(ray, Vec3{0.f, 9.f, 0.f}, Vec3{0.f, 1.f, 0.f}), {0.f, 9.f, 0.f});
		EXPECT_FALSE(intersectLinePlane(ray, Vec3{}, Vec3{1.f, 0.f, 0.f}).has_value());
	}

	TEST(MathGeometry, ScreenRayHitsWhatProjectsToThePixel) {
		const Vec3 cameraPos{2.f, 1.f, 10.f};
		const Mat4 view = inverseAffine(translate(Mat4{1.f}, cameraPos) * axisAngle(Vec3{0.f, 1.f, 0.f}, 0.3f).toMat4());
		const Mat4 projView = perspectiveRH_NO(radians(60.f), 16.f / 9.f, 0.1f, 100.f) * view;
		const Vec2 screen{1600.f, 900.f};

		const Vec3 target{0.5f, 2.f, -3.f};
		const Vec4 clip = projView * Vec4{target, 1.f};
		const Vec2 pixel{(clip.x / clip.w + 1.f) * 0.5f * screen.x, (1.f - clip.y / clip.w) * 0.5f * screen.y};

		const Ray ray = screenToWorldRay(projView, pixel, screen, cameraPos);
		EXPECT_NEAR(length(ray.direction), 1.f, kEps);
		expectNear(ray.direction, normalize(target - cameraPos), 1e-3f);

		const Ray centre = screenToWorldRay(projView, screen * 0.5f, screen, cameraPos);
		expectNear(centre.direction, axisAngle(Vec3{0.f, 1.f, 0.f}, 0.3f).rotateVector(Vec3{0.f, 0.f, -1.f}), 1e-3f);
	}

	TEST(MathGeometry, AngleBetweenVectorsIsCounterClockwise) {
		const Vec3 x{1.f, 0.f, 0.f};
		EXPECT_NEAR(calcAngleBetweenVectors(x, Vec3{0.f, 2.f, 0.f}), pi<float>() / 2, kEps);
		EXPECT_NEAR(calcAngleBetweenVectors(x, Vec3{0.f, -2.f, 0.f}), 3 * pi<float>() / 2, kEps);
		EXPECT_NEAR(calcAngleBetweenVectors(x, Vec3{}), 0.f, kEps);
		EXPECT_NEAR(calcAngleOnCircle(std::sqrt(2.f), 1.f), pi<float>() / 2, kEps);
	}

	TEST(MathProjection, SettersRebuildTheMatrix) {
		MathModule::PerspectiveProjection perspective(60.f, 1.5f, 0.1f, 100.f);
		expectNear(perspective.getProjectionsMatrix(), perspectiveRH_NO(radians(60.f), 1.5f, 0.1f, 100.f));

		perspective.setFOV(45.f);
		perspective.setNearFar(1.f, 50.f);
		expectNear(perspective.getProjectionsMatrix(), perspectiveRH_NO(radians(45.f), 1.5f, 1.f, 50.f));

		// no window size yet: the last good matrix stays
		const Mat4 before = perspective.getProjectionsMatrix();
		perspective.setAspect(0.f);
		EXPECT_TRUE(perspective.getProjectionsMatrix() == before);

		MathModule::OrthoProjection ortho({-2.f, -1.f}, {2.f, 1.f}, 0.5f, 20.f);
		ortho.setRightTop({4.f, 3.f});
		expectNear(ortho.getProjectionsMatrix(), orthoRH_NO(-2.f, 4.f, -1.f, 3.f, 0.5f, 20.f));
		EXPECT_TRUE(ortho != MathModule::OrthoProjection({-2.f, -1.f}, {2.f, 1.f}, 0.5f, 20.f));
	}
}

namespace SFE::MathTests {
	TEST(MathFrustum, CullFacesClassifiesInsideCrossingAndOutside) {
		const auto frustum = FrustumModule::createFrustum(orthoRH_NO(-10.f, 10.f, -10.f, 10.f, 1.f, 100.f));

		uint8_t faces = FrustumModule::kAllFrustumFaces;
		EXPECT_TRUE(FrustumModule::cullFrustumFaces(frustum, Vec3{0.f, 0.f, -50.f}, Vec3{1.f}, faces));
		EXPECT_EQ(faces, 0);

		faces = FrustumModule::kAllFrustumFaces;
		EXPECT_TRUE(FrustumModule::cullFrustumFaces(frustum, Vec3{10.f, 0.f, -50.f}, Vec3{1.f}, faces));
		EXPECT_EQ(faces, 0b000010); // only the right face cuts it

		faces = FrustumModule::kAllFrustumFaces;
		EXPECT_FALSE(FrustumModule::cullFrustumFaces(frustum, Vec3{0.f, 0.f, 10.f}, Vec3{1.f}, faces));
	}
}

#include "playback/core/camera/CameraBasisMath.h"

#include <glm/gtc/quaternion.hpp>
#include <glm/mat3x3.hpp>
#include <glm/matrix.hpp>

#include <cmath>
#include <limits>
#include <numbers>

#include "testing/test_framework.h"

namespace playback::core::camera {
namespace {

void expectVec3Near(glm::vec3 const& actual, glm::vec3 const& expected, float tol = 1.0e-4f) {
    EXPECT_NEAR(actual.x, expected.x, tol);
    EXPECT_NEAR(actual.y, expected.y, tol);
    EXPECT_NEAR(actual.z, expected.z, tol);
}

void expectBasisNear(CameraBasis const& actual, CameraBasis const& expected, float tol = 1.0e-4f) {
    expectVec3Near(actual.right, expected.right, tol);
    expectVec3Near(actual.up, expected.up, tol);
    expectVec3Near(actual.forward, expected.forward, tol);
}

TEST(CameraBasisMathTest, BasisFromStateAndAnglesFromBasisRoundTripAcrossPoses) {
    struct Pose {
        float yaw;
        float pitch;
        float roll;
    };

    Pose const poses[] = {
        {0.0f,    0.0f,   0.0f  },
        {45.0f,   20.0f,  0.0f  },
        {-90.0f,  -35.0f, 0.0f  },
        {135.0f,  60.0f,  25.0f },
        {-160.0f, -45.0f, -30.0f},
        {12.5f,   -15.0f, 85.0f },
    };

    for (auto const& pose : poses) {
        keyframe::CameraRenderState const state{10.0f, 64.0f, -20.0f, pose.yaw, pose.pitch, pose.roll, 70.0f};
        auto const                        basis  = basisFromState(state);
        auto const                        angles = anglesFromBasis(basis);
        EXPECT_NEAR(angles.yaw, pose.yaw, 1.0e-3f);
        EXPECT_NEAR(angles.pitch, pose.pitch, 1.0e-3f);
        EXPECT_NEAR(angles.roll, pose.roll, 1.0e-3f);
    }
}

TEST(CameraBasisMathTest, ViewMatrixRoundTripsThroughModelViewAndInverseView) {
    keyframe::CameraRenderState const state{128.5f, 72.25f, -45.75f, -52.0f, 18.5f, 14.0f, 70.0f};
    auto const                        expectedBasis = basisFromState(state);
    auto const                        view          = viewMatrix(glm::vec3{state.x, state.y, state.z}, expectedBasis);

    auto const fromModelView = basisFromModelView(view);
    ASSERT_TRUE(fromModelView.has_value());
    expectBasisNear(*fromModelView, expectedBasis);

    auto const inverseView     = glm::inverse(view);
    auto const fromInverseView = basisFromInverseView(inverseView);
    ASSERT_TRUE(fromInverseView.has_value());
    expectBasisNear(*fromInverseView, expectedBasis);

    glm::mat4x4 invalidMatrix{0.0f};
    EXPECT_FALSE(basisFromModelView(invalidMatrix).has_value());
    EXPECT_FALSE(basisFromInverseView(invalidMatrix).has_value());
}

TEST(CameraBasisMathTest, ApplyingOrientationPreservesWorldAndLocalEyePositions) {
    auto const original = basisFromState({0.f, 0.f, 0.f, 37.f, -22.f, 19.f, 70.f});
    auto const target   = basisFromState({0.f, 0.f, 0.f, -52.f, 18.f, 14.f, 70.f});
    for (auto const eye : {glm::vec3{128.5f, 72.25f, -45.75f}, glm::vec3{0.f}}) {
        auto const before   = viewMatrix(eye, original);
        auto const expected = viewMatrix(eye, target);
        float      matrix[16];
        for (int i = 0; i < 16; ++i) matrix[i] = before[i / 4][i % 4];
        ASSERT_TRUE(applyOrientationToViewMatrix(matrix, target));
        for (int i = 0; i < 16; ++i) {
            EXPECT_NEAR(matrix[i], expected[i / 4][i % 4], 1.e-4f);
        }
    }
}

TEST(CameraBasisMathTest, ApplyingPoseReplacesWorldEyeAndKeepsLocalTranslationZero) {
    auto const original = basisFromState({0.f, 0.f, 0.f, 37.f, -22.f, 19.f, 70.f});
    auto const target   = basisFromState({0.f, 0.f, 0.f, -52.f, 18.f, 14.f, 70.f});
    glm::vec3 const eye{18.f, 65.f, -8.f};
    for (float x : {0.f, 0.0009f, 0.0011f, 127.f}) {
        auto const before   = viewMatrix({x, 0.f, 0.f}, original);
        auto const expected = viewMatrix(x < 0.001f ? glm::vec3{0.f} : eye, target);
        float matrix[16];
        for (int i = 0; i < 16; ++i) matrix[i] = before[i / 4][i % 4];
        ASSERT_TRUE(applyCameraPoseToViewMatrix(matrix, eye, target));
        for (int i = 0; i < 16; ++i) EXPECT_FLOAT_EQ(matrix[i], expected[i / 4][i % 4]);
    }
}

TEST(CameraBasisMathTest, ApplyingPoseRejectsScaledOrNonOrthogonalColumnsWithoutWriting) {
    auto const basis = basisFromState({});
    for (int i : {0, 4, 8, 9}) {
        float matrix[16]{};
        matrix[0] = matrix[5] = matrix[10] = matrix[15] = 1.f;
        matrix[12] = 2.f;
        matrix[i] += 0.02f;
        EXPECT_FALSE(applyCameraPoseToViewMatrix(matrix, {9.f, 8.f, 7.f}, basis));
        EXPECT_FLOAT_EQ(matrix[12], 2.f);
        EXPECT_FLOAT_EQ(matrix[0], i == 0 ? 1.02f : 1.f);
    }
}

TEST(CameraBasisMathTest, ApplyingOrientationRejectsInvalidInputsWithoutPartialWrites) {
    auto basis = basisFromState({});
    float matrix[16]{};
    EXPECT_FALSE(applyOrientationToViewMatrix(nullptr, basis));
    EXPECT_FALSE(applyOrientationToViewMatrix(matrix, basis));
    matrix[0] = matrix[5] = matrix[15] = 1.f;
    for (float scale : {0.49f, 2.01f}) {
        matrix[10] = scale;
        EXPECT_FALSE(applyOrientationToViewMatrix(matrix, basis));
    }
    matrix[10] = 1.f;
    matrix[15] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(applyOrientationToViewMatrix(matrix, basis));
    matrix[15] = 1.f;
    matrix[12] = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(applyOrientationToViewMatrix(matrix, basis));
    matrix[12] = 2.f;
    basis.forward.z = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(applyOrientationToViewMatrix(matrix, basis));
    basis = basisFromState({});
    basis.right.x = (std::numeric_limits<float>::max)();
    EXPECT_FALSE(applyOrientationToViewMatrix(matrix, basis));
    EXPECT_FLOAT_EQ(matrix[0], 1.f);
    EXPECT_FLOAT_EQ(matrix[12], 2.f);
}

TEST(CameraBasisMathTest, BasisFromOrientationAcceptsUnitAndUnnormalizedAndRejectsInvalid) {
    keyframe::CameraRenderState const state{0.0f, 0.0f, 0.0f, 37.0f, -22.0f, 19.0f, 70.0f};
    auto const                        expectedBasis = basisFromState(state);
    glm::mat3 const                   cameraToWorld{expectedBasis.right, expectedBasis.up, -expectedBasis.forward};
    glm::qua<float> const             unitOrientation = glm::quat_cast(cameraToWorld);

    auto const fromUnit = basisFromOrientation(unitOrientation);
    ASSERT_TRUE(fromUnit.has_value());
    expectBasisNear(*fromUnit, expectedBasis);

    glm::qua<float> const scaledOrientation = unitOrientation * 3.75f;
    auto const            fromScaled        = basisFromOrientation(scaledOrientation);
    ASSERT_TRUE(fromScaled.has_value());
    expectBasisNear(*fromScaled, expectedBasis);

    EXPECT_FALSE(basisFromOrientation(glm::qua<float>{0.0f, 0.0f, 0.0f, 0.0f}).has_value());

    float const kNan = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(basisFromOrientation(glm::qua<float>{kNan, 0.0f, 0.0f, 0.0f}).has_value());
    EXPECT_FALSE(basisFromOrientation(glm::qua<float>{1.0f, kNan, 0.0f, 0.0f}).has_value());
}

TEST(CameraBasisMathTest, BasisValidationAndBasisFromAxesHandleOrthogonalAndInvalidInputs) {
    glm::vec3 const right{-2.0f, 0.0f, 0.0f};
    glm::vec3 const up{0.0f, 3.0f, 0.0f};
    glm::vec3 const forward{0.0f, 0.0f, 4.0f};

    EXPECT_TRUE(isValidCameraDirection(right));
    EXPECT_TRUE(isValidCameraBasis(right, up, forward));

    auto const normalizedBasis = basisFromAxes(right, up, forward);
    ASSERT_TRUE(normalizedBasis.has_value());
    expectVec3Near(normalizedBasis->right, glm::vec3{-1.0f, 0.0f, 0.0f});
    expectVec3Near(normalizedBasis->up, glm::vec3{0.0f, 1.0f, 0.0f});
    expectVec3Near(normalizedBasis->forward, glm::vec3{0.0f, 0.0f, 1.0f});

    // Non-orthogonal axes (dot = 0.2 >= 0.08 tolerance).
    glm::vec3 const skewedUp{0.2f, 1.0f, 0.0f};
    EXPECT_FALSE(isValidCameraBasis(right, skewedUp, forward));
    EXPECT_FALSE(basisFromAxes(right, skewedUp, forward).has_value());

    // Zero vector rejected.
    glm::vec3 const zero{0.0f, 0.0f, 0.0f};
    EXPECT_FALSE(isValidCameraDirection(zero));
    EXPECT_FALSE(isValidCameraBasis(zero, up, forward));
    EXPECT_FALSE(basisFromAxes(zero, up, forward).has_value());

    // NaN vector rejected.
    float const     kNan = std::numeric_limits<float>::quiet_NaN();
    glm::vec3 const nanVec{kNan, 0.0f, 0.0f};
    EXPECT_FALSE(isValidCameraDirection(nanVec));
    EXPECT_FALSE(isValidCameraBasis(nanVec, up, forward));
    EXPECT_FALSE(basisFromAxes(nanVec, up, forward).has_value());
}

TEST(CameraBasisMathTest, CameraFovDegreesConvertsRadiansPreservesDegreesAndFallsBackOnInvalid) {
    float const seventyDegInRad = 70.0f * kRadiansPerDegree;
    EXPECT_NEAR(cameraFovDegrees(seventyDegInRad), 70.0f, 1.0e-4f);
    EXPECT_NEAR(cameraFovDegrees(std::numbers::pi_v<float>), 180.0f, 1.0e-4f);

    EXPECT_FLOAT_EQ(cameraFovDegrees(90.0f), 90.0f);
    EXPECT_FLOAT_EQ(cameraFovDegrees(70.0f), 70.0f);

    EXPECT_FLOAT_EQ(cameraFovDegrees(0.0f), kDefaultCameraFov);
    EXPECT_FLOAT_EQ(cameraFovDegrees(-5.0f), kDefaultCameraFov);
    EXPECT_FLOAT_EQ(cameraFovDegrees(std::numeric_limits<float>::quiet_NaN()), kDefaultCameraFov);
    EXPECT_FLOAT_EQ(cameraFovDegrees(std::numeric_limits<float>::infinity()), kDefaultCameraFov);
}

} // namespace
} // namespace playback::core::camera

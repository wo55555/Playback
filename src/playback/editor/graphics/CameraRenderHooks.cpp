#include "CameraRenderHooks.h"

#include "playback/editor/input/EditorInput.h"
#include "playback/game/AdaptiveHook.h"
#include "playback/game/Services.h"
#include "playback/game/compat/RenderCompat.h"
#include "playback/integration/CompatClock.h"
#include "playback/keyframe/CameraProjectionMath.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/ports/PlatformHost.h"
#include "playback/replay/ReplaySession.h"
#include "playback/visuals/ReplayEntityInterpolator.h"
#include "playback/visuals/ReplayFirstPersonHandHooks.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/renderer/game/GameRenderer.h"
#include "mc/client/renderer/game/LevelRendererCamera.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/deps/ecs/gamerefs_entity/GameRefsEntity.h"
#include "mc/deps/minecraft_camera/CameraRegistry.h"
#include "mc/deps/minecraft_camera/components/ActiveCameraComponent.h"
#include "mc/deps/minecraft_camera/components/CameraComponent.h"
#include "mc/deps/minecraft_camera/components/RenderCameraComponent.h"
#include "mc/deps/minecraft_renderer/objects/ViewRenderObject.h"
#include "mc/deps/renderer/Camera.h"
#include "mc/deps/vanilla_camera/CameraAPI.h"
#include "mc/external/bgfx/Context.h"
#include "mc/world/actor/player/Player.h"

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <limits>
#include <mutex>
#include <numbers>
#include <optional>
#include <utility>
#include <vector>

namespace playback::editor::graphics {

namespace {

constexpr float PositionTolerance  = 0.02f;
constexpr float DirectionTolerance = 0.002f;
// Mod first-person camera effects (recoil, camera bones, shake) rotate the view around the eye without moving it.
constexpr float FirstPersonDirectionMinCos = 0.8660254f; // cos(30 deg)
constexpr float RadiansPerDegree           = std::numbers::pi_v<float> / 180.0f;

std::atomic_bool                gInstalled{};
std::atomic<uint64_t>           gPreviewFrameSerial{};
std::array<std::atomic_bool, 2> gMissingSampleLogged{};
std::array<std::atomic_bool, 2> gApplicationFailureLogged{};
std::array<std::atomic_bool, 2> gFinalViewFailureLogged{};
std::array<std::atomic_bool, 2> gCameraEcsFailureLogged{};

thread_local std::optional<keyframe::CameraRenderState> gParkedObserverCamera;
// The recorded player's eye pose for the frame being drawn; the camera components carry it into the vanilla view.
thread_local std::optional<keyframe::CameraRenderState> gFollowCamera;
// A paused preview leaves the view to the teleported observer and only carries the keyframe FOV.
thread_local std::optional<float>          gPausedFov;
std::mutex                                 gRendererCameraMutex;
std::optional<keyframe::CameraRenderState> gRendererCameraState;
std::optional<RenderCameraProjection>      gRenderCameraProjection;
std::optional<RenderCameraProjection>      gSubmittedCameraProjection;

// Frame* cannot be matched to a submission, so Context::frame queues projections and $submit consumes in order.
std::array<std::optional<RenderCameraProjection>, 4> gFrameProjections;
size_t                                               gNextProjectionSlot{};
size_t                                               gNextConsumeSlot{};

size_t sourceIndex(keyframe::CameraTimelineSource source) noexcept {
    return source == keyframe::CameraTimelineSource::Export ? 1U : 0U;
}

char const* sourceName(keyframe::CameraTimelineSource source) noexcept {
    return source == keyframe::CameraTimelineSource::Export ? "export" : "preview";
}

bool finite(keyframe::CameraRenderState const& state) noexcept {
    return std::isfinite(state.x) && std::isfinite(state.y) && std::isfinite(state.z) && std::isfinite(state.yaw)
        && std::isfinite(state.pitch) && std::isfinite(state.roll) && std::isfinite(state.fov) && state.fov > 1.0f
        && state.fov < 179.0f;
}

bool finite(::glm::vec3 const& value) noexcept {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

float dot(::glm::vec3 const& left, ::glm::vec3 const& right) noexcept {
    return left.x * right.x + left.y * right.y + left.z * right.z;
}

::glm::vec3 normalized(::glm::vec3 value) noexcept {
    float const length = std::sqrt(dot(value, value));
    if (!std::isfinite(length) || length <= 0.0001f) return {};
    return value / length;
}

float maxError(::glm::vec3 const& actual, ::glm::vec3 const& expected) noexcept {
    if (!finite(actual) || !finite(expected)) return std::numeric_limits<float>::infinity();
    return std::max({
        std::abs(actual.x - expected.x),
        std::abs(actual.y - expected.y),
        std::abs(actual.z - expected.z),
    });
}

float maxError(Vec3 const& actual, ::glm::vec3 const& expected) noexcept {
    return maxError(::glm::vec3{actual.x, actual.y, actual.z}, expected);
}

template <typename T>
bool finite(::glm::mat<4, 4, T> const& value) noexcept {
    for (int column = 0; column < 4; ++column) {
        for (int row = 0; row < 4; ++row) {
            if (!std::isfinite(value[column][row])) return false;
        }
    }
    return true;
}

struct CameraBasis {
    ::glm::vec3 right{};
    ::glm::vec3 up{};
    ::glm::vec3 forward{};
};

CameraBasis basisFromState(keyframe::CameraRenderState const& state) noexcept {
    float const yawRadians   = state.yaw * RadiansPerDegree;
    float const pitchRadians = state.pitch * RadiansPerDegree;
    float const sinYaw       = std::sin(yawRadians);
    float const cosYaw       = std::cos(yawRadians);
    float const sinPitch     = std::sin(pitchRadians);
    float const cosPitch     = std::cos(pitchRadians);

    CameraBasis result{
        {-cosYaw,            0.0f,      -sinYaw          },
        {-sinYaw * sinPitch, cosPitch,  cosYaw * sinPitch},
        {-sinYaw * cosPitch, -sinPitch, cosYaw * cosPitch},
    };

    float const rollRadians = state.roll * RadiansPerDegree;
    if (std::abs(rollRadians) > std::numeric_limits<float>::epsilon()) {
        float const cosine = std::cos(rollRadians);
        float const sine   = std::sin(rollRadians);
        auto const  right  = result.right;
        auto const  up     = result.up;
        result.right       = right * cosine + up * sine;
        result.up          = up * cosine - right * sine;
    }

    result.right   = normalized(result.right);
    result.up      = normalized(result.up);
    result.forward = normalized(result.forward);
    return result;
}

::glm::vec3 inverseViewPosition(mce::Camera const& camera) noexcept {
    auto const& inverse = camera.mInverseViewMatrix.get();
    return {inverse[3].x, inverse[3].y, inverse[3].z};
}

::glm::vec3 inverseViewForward(mce::Camera const& camera) noexcept {
    auto const& inverse = camera.mInverseViewMatrix.get();
    return normalized({-inverse[2].x, -inverse[2].y, -inverse[2].z});
}

struct CameraVerification {
    float publicPositionError{std::numeric_limits<float>::infinity()};
    float publicDirectionError{std::numeric_limits<float>::infinity()};
    float viewPositionError{std::numeric_limits<float>::infinity()};
    float viewDirectionError{std::numeric_limits<float>::infinity()};

    [[nodiscard]] bool valid() const noexcept {
        return publicPositionError <= PositionTolerance && publicDirectionError <= DirectionTolerance
            && viewPositionError <= PositionTolerance && viewDirectionError <= DirectionTolerance;
    }
};

CameraVerification
verifyCamera(mce::Camera const& camera, ::glm::vec3 const& position, CameraBasis const& basis) noexcept {
    return {
        maxError(camera.mPosition.get(), position),
        maxError(normalized(camera.mForward.get()), basis.forward),
        maxError(inverseViewPosition(camera), position),
        maxError(inverseViewForward(camera), basis.forward),
    };
}

::glm::mat4x4 viewMatrix(::glm::vec3 const& position, CameraBasis const& basis) noexcept {
    auto result = ::glm::mat4x4{1.0f};
    result[0]   = {basis.right.x, basis.up.x, -basis.forward.x, 0.0f};
    result[1]   = {basis.right.y, basis.up.y, -basis.forward.y, 0.0f};
    result[2]   = {basis.right.z, basis.up.z, -basis.forward.z, 0.0f};
    result[3]   = {
        -dot(basis.right, position),
        -dot(basis.up, position),
        dot(basis.forward, position),
        1.0f,
    };
    return result;
}

void writeCameraPose(mce::Camera& camera, ::glm::vec3 const& position, CameraBasis const& basis) noexcept {
    float const nativeFov    = camera.mFov;
    float const nativeAspect = camera.mAspectRatio;

    camera.viewMatrixStack->getTop()._m = viewMatrix(position, basis);
    camera.viewMatrixStack->_isDirty    = true;
    camera.updateViewMatrixDependencies();

    camera.mPosition    = position;
    camera.mRight       = basis.right;
    camera.mUp          = basis.up;
    camera.mForward     = basis.forward;
    camera.mFov         = nativeFov;
    camera.mAspectRatio = nativeAspect;
}

void writeLocalCameraPose(mce::Camera& camera, CameraBasis const& basis) noexcept {
    float const nativeFov    = camera.mFov;
    float const nativeAspect = camera.mAspectRatio;

    camera.viewMatrixStack->getTop()._m = viewMatrix({}, basis);
    camera.viewMatrixStack->_isDirty    = true;
    camera.updateViewMatrixDependencies();

    camera.mPosition    = ::glm::vec3{};
    camera.mRight       = basis.right;
    camera.mUp          = basis.up;
    camera.mForward     = basis.forward;
    camera.mFov         = nativeFov;
    camera.mAspectRatio = nativeAspect;
}

void writeCameraSpaces(
    std::array<mce::Camera*, 2> const& localCameras,
    mce::Camera&                       worldCamera,
    ::glm::vec3 const&                 position,
    CameraBasis const&                 basis
) noexcept {
    std::array<mce::Camera*, 2> applied{};
    size_t                      appliedCount{};
    for (auto* camera : localCameras) {
        if (!camera || camera == &worldCamera) continue;
        auto const appliedEnd = applied.begin() + static_cast<std::ptrdiff_t>(appliedCount);
        if (std::find(applied.begin(), appliedEnd, camera) != appliedEnd) {
            continue;
        }
        writeLocalCameraPose(*camera, basis);
        applied[appliedCount++] = camera;
    }
    writeCameraPose(worldCamera, position, basis);
}

void writeLevelCameraPose(LevelRendererPlayer& level, ::glm::vec3 const& position, CameraBasis const& basis) noexcept {
    level.mCameraPos       = Vec3{position.x, position.y, position.z};
    level.mCameraTargetPos = Vec3{position.x, position.y, position.z};
    level.mCameraForward   = Vec3{basis.forward.x, basis.forward.y, basis.forward.z};
    level.mCameraUp        = Vec3{basis.up.x, basis.up.y, basis.up.z};
}

// The export observer is teleported onto the sample and vanilla renders it; only roll needs the camera rewritten.
bool exportNeedsRoll(keyframe::CameraRenderState const& state) noexcept { return std::abs(state.roll) > 0.01f; }

bool vanillaViewReachedSample(
    LevelRendererPlayer& level,
    ::glm::vec3 const&   position,
    CameraBasis const&   basis,
    bool                 firstPerson
) noexcept {
    auto const& worldCamera = level.mWorldSpaceCamera.get();
    auto const  forward     = inverseViewForward(worldCamera);
    // The nausea distortion turns the built view around the eye, so only its direction legitimately differs.
    // First-person mod hooks (camera bones, recoil, shake) can also tilt the view around the eye, so allow a loose
    // angular bound while keeping all position checks strict.
    bool const directionReached =
        visuals::isReplayNauseaDistortionActive()
        || (firstPerson ? (finite(forward) && dot(forward, basis.forward) >= FirstPersonDirectionMinCos)
                        : (maxError(forward, basis.forward) <= DirectionTolerance));
    return maxError(level.mCameraPos.get(), position) <= PositionTolerance
        && maxError(inverseViewPosition(worldCamera), position) <= PositionTolerance && directionReached;
}

void logMissingSample(keyframe::CameraTimelineRenderContext const& context) noexcept {
    auto& logged = gMissingSampleLogged[sourceIndex(context.source)];
    if (logged.exchange(true, std::memory_order_acq_rel)) return;
    ports::logDebug(
        "Camera render context has no sample (source={}, token={}, frame={}, tick={}/{})",
        sourceName(context.source),
        context.renderToken,
        context.frameIndex,
        context.time.numerator,
        context.time.denominator
    );
}

::glm::qua<float> orientationFromBasis(CameraBasis const& basis) noexcept {
    ::glm::mat3 const cameraToWorld{basis.right, basis.up, -basis.forward};
    return ::glm::normalize(::glm::quat_cast(cameraToWorld));
}

// Writes the pose into the active camera components.
bool applyCameraEcsPose(keyframe::CameraRenderState const& state, bool applyFov, size_t& targets) noexcept {
    targets = 0;
    if (!finite(state)) return false;

    auto client   = playback::game::clientInstance();
    auto registry = client ? client->getCameraRegistry() : Bedrock::NonOwnerPointer<CameraRegistry>{};
    if (!registry) return false;

    auto const position     = ::glm::vec3{state.x, state.y, state.z};
    auto const basis        = basisFromState(state);
    auto const modelView    = viewMatrix(position, basis);
    auto const componentFov = state.fov * RadiansPerDegree;

    struct AppliedComponent {
        MinecraftCamera::CameraComponent* component{};
        ::glm::qua<float>                 orientation{};
    };
    std::vector<AppliedComponent> components;
    components.reserve(registry->mCameraEntities->size() + 1);

    auto applyEntity = [&](EntityContext& entity, bool gameCamera) {
        auto* component = entity.tryGetComponent<MinecraftCamera::CameraComponent>().as_ptr();
        if (!component) return;
        if (!gameCamera && !entity.hasComponent<MinecraftCamera::ActiveCameraComponent>()
            && !entity.hasComponent<MinecraftCamera::RenderCameraComponent>()) {
            return;
        }
        if (std::ranges::find(components, component, &AppliedComponent::component) != components.end()) return;

        auto const orientation  = orientationFromBasis(basis);
        component->mPosition    = position;
        component->mOrientation = orientation;
        if (applyFov) component->mFieldOfView = componentFov;
        component->mSavedModelView->_m = modelView;
        components.push_back({component, orientation});
    };

    auto& gameCamera = registry->mGameCamera.get();
    if (gameCamera) applyEntity(*gameCamera, true);
    for (auto& cameraEntity : registry->mCameraEntities.get()) {
        if (cameraEntity) applyEntity(*cameraEntity, false);
    }

    bool verified = !components.empty();
    for (auto const& applied : components) {
        auto const& appliedOrientation = applied.component->mOrientation.get();
        float const orientationDot     = std::abs(::glm::dot(appliedOrientation, applied.orientation));
        verified = verified && maxError(applied.component->mPosition.get(), position) <= PositionTolerance
                && (!applyFov || std::abs(applied.component->mFieldOfView - componentFov) <= 0.001f)
                && std::isfinite(orientationDot) && orientationDot >= 0.9999f;
    }
    targets = components.size();
    return verified;
}

bool applyCameraEcs(keyframe::CameraTimelineRenderContext const& context) noexcept {
    if (!context.sample) return false;

    size_t     targets  = 0;
    bool const verified = applyCameraEcsPose(context.sample->state, true, targets);

    auto&      failureFlag = gCameraEcsFailureLogged[sourceIndex(context.source)];
    bool const logFailure  = !verified && !failureFlag.exchange(true, std::memory_order_acq_rel);
    if (logFailure) {
        ports::logError(
            "Camera sample did not reach the camera ECS (source={}, token={}, frame={}, tick={}/{}, cameraId={}, "
            "targets={})",
            sourceName(context.source),
            context.renderToken,
            context.frameIndex,
            context.time.numerator,
            context.time.denominator,
            context.sample->cameraId,
            targets
        );
    }
    return verified;
}

// The followed player's pose drives the vanilla camera through the same components as the export, so every derived
// matrix agrees; rewriting the finished cameras left the world camera's inverse view on the observer.
bool applyFollowCameraEcs(keyframe::CameraRenderState const& state) noexcept {
    size_t targets = 0;
    return applyCameraEcsPose(state, true, targets);
}

void publishRenderCameraProjection(
    mce::Camera&                                      worldCamera,
    mce::Camera*                                      clientCamera,
    std::optional<visuals::ReplaySampleTime> const&   sampleTime,
    std::optional<keyframe::CameraRenderState> const& sampledState = std::nullopt
) noexcept;

bool applyTimelineCamera(
    LevelRendererPlayer&                         level,
    mce::Camera&                                 setupCamera,
    keyframe::CameraTimelineRenderContext const& context
) noexcept {
    if (!context.sample) {
        logMissingSample(context);
        return false;
    }

    auto const& sample = *context.sample;
    if (!finite(sample.state)) return false;

    auto const position = ::glm::vec3{sample.state.x, sample.state.y, sample.state.z};
    auto const basis    = basisFromState(sample.state);
    if (!finite(position) || !finite(basis.right) || !finite(basis.up) || !finite(basis.forward)) return false;

    auto  client       = playback::game::clientInstance();
    auto* clientCamera = client ? &client->getCamera() : nullptr;
    auto* worldCamera  = &level.mWorldSpaceCamera.get();

    writeCameraSpaces({&setupCamera, clientCamera}, *worldCamera, position, basis);
    writeLevelCameraPose(level, position, basis);
    // Publish here so the overlay's view matches the pose this frame is rendered with.
    if (context.source == keyframe::CameraTimelineSource::Preview) {
        publishRenderCameraProjection(*worldCamera, clientCamera, context.time, sample.state);
    }

    auto const localPosition  = ::glm::vec3{};
    auto const setupExpected  = &setupCamera == worldCamera ? position : localPosition;
    auto const clientExpected = clientCamera == worldCamera ? position : localPosition;
    auto const setupCheck     = verifyCamera(setupCamera, setupExpected, basis);
    auto const clientCheck = clientCamera ? verifyCamera(*clientCamera, clientExpected, basis) : CameraVerification{};
    auto const worldCheck  = verifyCamera(*worldCamera, position, basis);

    float const levelPositionError =
        std::max(maxError(level.mCameraPos.get(), position), maxError(level.mCameraTargetPos.get(), position));
    float const levelDirectionError = maxError(
        normalized({level.mCameraForward->x, level.mCameraForward->y, level.mCameraForward->z}),
        basis.forward
    );
    bool const verified = setupCheck.valid() && (!clientCamera || clientCheck.valid()) && worldCheck.valid()
                       && levelPositionError <= PositionTolerance && levelDirectionError <= DirectionTolerance;

    auto&      failureFlag = gApplicationFailureLogged[sourceIndex(context.source)];
    bool const logFailure  = !verified && !failureFlag.exchange(true, std::memory_order_acq_rel);
    if (logFailure) {
        ports::logError(
            "Camera sample did not reach the renderer-owned world camera (source={}, token={}, frame={}, "
            "worldErrors=({}, {}, {}, {}), levelErrors=({}, {}))",
            sourceName(context.source),
            context.renderToken,
            context.frameIndex,
            worldCheck.publicPositionError,
            worldCheck.viewPositionError,
            worldCheck.publicDirectionError,
            worldCheck.viewDirectionError,
            levelPositionError,
            levelDirectionError
        );
    }
    return verified;
}

void applyObserverCamera(
    LevelRendererPlayer&               level,
    mce::Camera&                       setupCamera,
    keyframe::CameraRenderState const& state
) noexcept {
    if (!finite(state)) return;
    auto const position = ::glm::vec3{state.x, state.y, state.z};
    auto const basis    = basisFromState(state);
    if (!finite(position) || !finite(basis.right) || !finite(basis.up) || !finite(basis.forward)) return;

    auto  client       = playback::game::clientInstance();
    auto* clientCamera = client ? &client->getCamera() : nullptr;
    auto* worldCamera  = &level.mWorldSpaceCamera.get();
    writeCameraSpaces({&setupCamera, clientCamera}, *worldCamera, position, basis);
    writeLevelCameraPose(level, position, basis);
}

// Server sync drift must not cancel parking; only player input does.
bool observerStillParked() noexcept {
    return replay::ReplaySession::getInstance().getReplayPlayer() != nullptr && !editor::input::isGameInputCaptured();
}

bool isPerspective(::glm::mat4x4 const& projection) noexcept {
    return finite(projection) && std::abs(projection[2][3]) > 0.5f;
}

float nearPlaneOf(mce::Camera const& camera) noexcept {
    return std::isfinite(camera.mZNear) && camera.mZNear > 0.0f ? camera.mZNear : 0.05f;
}

// Recover the near plane from the matrix itself; mZNear is not a dependable member offset.
float nearPlaneOfProjection(::glm::mat4x4 const& projection, float fallback) noexcept {
    float const c = projection[2][2];
    float const d = projection[3][2];
    float const s = projection[2][3];
    if (!std::isfinite(c) || !std::isfinite(d) || !std::isfinite(s) || std::abs(s) < 0.5f) return fallback;
    // Reverse-Z and infinite-far projections leave c at 0 or -1, where d alone gives the near plane.
    float const denom     = c + s;
    float const nearPlane = std::abs(denom) > 1.0e-6f ? d / denom : (std::abs(c) > 1.0e-6f ? d / c : d);
    return std::isfinite(nearPlane) && nearPlane > 1.0e-4f && nearPlane < 16.0f ? nearPlane : fallback;
}

// World camera owns the view; projection falls back to the client camera, then a synthesized perspective.
void publishRenderCameraProjection(
    mce::Camera&                                      worldCamera,
    mce::Camera*                                      clientCamera,
    std::optional<visuals::ReplaySampleTime> const&   sampleTime,
    std::optional<keyframe::CameraRenderState> const& sampledState
) noexcept {
    auto const view = game::compat::cameraViewMatrix(worldCamera);

    std::optional<::glm::mat4x4> projection;
    float                        zNear = nearPlaneOf(worldCamera);
    if (auto const world = game::compat::cameraProjectionMatrix(worldCamera); isPerspective(world)) {
        projection = world;
    } else if (clientCamera) {
        if (auto const client = game::compat::cameraProjectionMatrix(*clientCamera); isPerspective(client)) {
            projection = client;
            zNear      = nearPlaneOf(*clientCamera);
        }
    }
    if (!projection) {
        auto const& reference = clientCamera ? *clientCamera : worldCamera;
        float const fov       = reference.mFov;
        float const aspect    = reference.mAspectRatio;
        if (std::isfinite(fov) && fov > 1.0f && fov < 179.0f && std::isfinite(aspect) && aspect > 0.01f) {
            zNear      = nearPlaneOf(reference);
            projection = ::glm::perspective(fov * RadiansPerDegree, aspect, zNear, 4096.0f);
        }
    }

    if (!projection || !finite(view)) return;
    auto const transform = ::glm::dmat4{*projection} * ::glm::dmat4{view};
    // w equals view-space depth for a perspective projection, so the clip bound is the near plane itself.
    float const nearW = std::max(0.001f, nearPlaneOfProjection(*projection, zNear));
    if (!finite(transform)) return;

    std::scoped_lock lock(gRendererCameraMutex);
    gRenderCameraProjection = RenderCameraProjection{transform, nearW, sampleTime, sampledState};
}

thread_local std::optional<keyframe::CameraRenderState> gPausedAppliedPose;
thread_local uint64_t                                   gPausedAppliedSeekCount{};

// While paused the observer camera is only refreshed when the sample changes or a seek lands, never against player
// input.
void syncPausedParkedCamera(replay::ReplaySession& replay) noexcept {
    if (replay.isSeekPending() || editor::input::isGameInputCaptured()) return;

    auto const time = replay.getCameraRenderSampleTime();
    if (!time) return;
    auto const sample = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Preview, *time);
    if (!sample) {
        gPausedAppliedPose.reset();
        return;
    }

    auto const seekCount = replay.seekFinishCount();
    if (gPausedAppliedPose == sample->state && gPausedAppliedSeekCount == seekCount) return;
    gPausedAppliedPose      = sample->state;
    gPausedAppliedSeekCount = seekCount;
    // The observer is teleported onto the pose without a roll; keep the pose only when the camera has to be rewritten.
    if (exportNeedsRoll(sample->state)) gParkedObserverCamera = sample->state;
    else gParkedObserverCamera.reset();
    gPausedFov = sample->state.fov;
}

// Vanilla builds the view from the camera components, so a roll has to be written there before the frame renders.
void applyPreviewRollEcs(keyframe::CameraRenderState const& state) noexcept {
    if (!exportNeedsRoll(state)) return;
    size_t targets = 0;
    (void)applyCameraEcsPose(state, false, targets);
}

void setPreviewSubjectHidden(bool hidden) noexcept {
    if (visuals::isReplaySubjectHiddenFor(visuals::SubjectHideReason::Preview) == hidden) return;
    visuals::setReplaySubjectHidden(visuals::SubjectHideReason::Preview, hidden);
}

keyframe::CameraTimelineRenderContextHandle makePreviewRenderContext() noexcept {
    auto& replay = replay::ReplaySession::getInstance();

    auto const clear = [] { keyframe::setPreviewCameraApplied(false); };

    // Following (the user's or a person camera track's) leaves the camera to the observer parked on the subject.
    if (replay.isFollowViewActive()) {
        gPausedAppliedPose.reset();
        gPausedFov.reset();
        gParkedObserverCamera.reset();
        clear();
        return {};
    }

    if (!keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Preview)) {
        gPausedAppliedPose.reset();
        gPausedFov.reset();
        clear();
        return {};
    }
    if (replay.isPaused()) {
        clear();
        syncPausedParkedCamera(replay);
        if (gPausedAppliedPose && observerStillParked()) applyPreviewRollEcs(*gPausedAppliedPose);
        return {};
    }
    gPausedAppliedPose.reset();
    gPausedFov.reset();

    auto const time = replay.getCameraRenderSampleTime();
    if (!time) {
        clear();
        return {};
    }
    auto sample = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Preview, *time);
    if (!sample) {
        clear();
        return {};
    }

    auto const serial = gPreviewFrameSerial.fetch_add(1, std::memory_order_relaxed) + 1;
    keyframe::setPreviewCameraApplied(true);
    keyframe::setLastPreviewPose(sample->state);
    gParkedObserverCamera = sample->state;
    applyPreviewRollEcs(sample->state);
    return keyframe::publishCameraTimelineRenderContext(
        keyframe::CameraTimelineRenderContext{
            *time,
            keyframe::CameraTimelineSource::Preview,
            0,
            std::move(sample),
            {},
            serial,
        }
    );
}

LL_TYPE_INSTANCE_HOOK(
    ReplayCameraFrameScopeHook,
    ll::memory::HookPriority::Lowest,
    GameRenderer,
    &GameRenderer::renderCurrentFrame,
    void,
    float partialTick
) {
    auto const existing = keyframe::currentCameraTimelineRenderContext();
    if (existing && existing->source == keyframe::CameraTimelineSource::Export) {
        // The export hides the subject per frame itself; a preview hide left over would leak into its camera cuts.
        setPreviewSubjectHidden(false);
        // The offline clock already writes the sample fraction into the native alpha.
        integration::setCompatReplayPartial(std::nullopt);
        replay::ReplaySession::getInstance().publishCompatSnapshot();
        (void)applyCameraEcs(*existing);
        origin(partialTick);
        return;
    }

    // Vanilla interpolates on the client tick, which only matches the replay tick at 1x; drive the pose ourselves.
    auto& replay = replay::ReplaySession::getInstance();
    // Native alpha keeps cycling while paused; pistons must hold the same fraction as the entity poses.
    integration::setCompatReplayPartial(replay.previewPartialTick());
    replay.publishCompatSnapshot();
    // The native hand animation reads the frame alpha, so a paused frame must not feed it the cycling value.
    if (replay.isPaused()) partialTick = replay.previewPartialTick();
    // Person camera tracks render through the follow view, which hides the subject itself.
    setPreviewSubjectHidden(false);
    auto entityTime = replay.getEntityRenderSampleTime();
    // Tick 0 has no entity sample yet, but the followed player must already be hidden and its hands drawn.
    if (!entityTime && replay.isFollowViewActive()) entityTime = replay.getCameraRenderSampleTime();
    if (entityTime && replay.isFollowViewActive()) (void)visuals::sampleReplaySubjectViewWeight(*entityTime);
    auto pose     = entityTime ? replay.createReplayEntityRenderScope(*entityTime) : nullptr;
    gFollowCamera = replay.pinFollowObserverForRender(entityTime);
    if (gFollowCamera) (void)applyFollowCameraEcs(*gFollowCamera);
    struct FollowCameraReset {
        ~FollowCameraReset() { gFollowCamera.reset(); }
    } followCameraReset;

    auto const context = makePreviewRenderContext();
    if (!context) {
        keyframe::clearCameraTimelineRenderContext(keyframe::CameraTimelineSource::Preview);
        if (!keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Preview)) gParkedObserverCamera.reset();
        origin(partialTick);
        return;
    }

    {
        keyframe::ScopedCameraTimelineRenderContext scope(context);
        origin(partialTick);
    }
    keyframe::clearCameraTimelineRenderContext(keyframe::CameraTimelineSource::Preview, context);
}

LL_TYPE_INSTANCE_HOOK(
    ReplayCameraSubmitFrameHook,
    ll::memory::HookPriority::Lowest,
    bgfx::Context,
    &bgfx::Context::frame,
    uint,
    uint flags
) {
    // Queue the projection this frame was submitted with; $submit consumes it in the same order.
    {
        std::scoped_lock lock(gRendererCameraMutex);
        gFrameProjections[gNextProjectionSlot++ % gFrameProjections.size()] = gRenderCameraProjection;
    }
    return origin(flags);
}

LL_TYPE_INSTANCE_HOOK(
    ReplayCameraFovHook,
    ll::memory::HookPriority::Lowest,
    LevelRendererPlayer,
    &LevelRendererPlayer::getFov,
    float,
    float amount,
    bool  enableVariableFov
) {
    float const native = origin(amount, enableVariableFov);
    // The followed player's recorded FOV carries the spyglass zoom the observer never has.
    if (gFollowCamera) return enableVariableFov ? gFollowCamera->fov : native;
    // The hand projection takes getFov(false), a fixed 70 in vanilla; the timeline FOV would shrink the hands.
    if (!enableVariableFov) return native;
    auto const context = keyframe::currentCameraTimelineRenderContext();
    if (context && context->sample && finite(context->sample->state)) return context->sample->state.fov;
    if (gPausedFov && observerStillParked()) return *gPausedFov;
    return gParkedObserverCamera && observerStillParked() ? gParkedObserverCamera->fov : native;
}

std::optional<float> resolveOverrideFovDegrees() {
    if (gFollowCamera) return gFollowCamera->fov;
    auto const context = keyframe::currentCameraTimelineRenderContext();
    if (context && context->sample && finite(context->sample->state)) return context->sample->state.fov;
    if (gPausedFov && observerStillParked()) return *gPausedFov;
    if (gParkedObserverCamera && observerStillParked()) return gParkedObserverCamera->fov;
    return std::nullopt;
}

void publishRendererCameraState(LevelRendererPlayer const& level, mce::Camera& camera) noexcept {
    auto const position    = ::glm::vec3{level.mCameraPos->x, level.mCameraPos->y, level.mCameraPos->z};
    auto const projection  = game::compat::cameraProjectionMatrix(camera);
    bool const perspective = isPerspective(projection);
    auto       direction   = normalized({level.mCameraForward->x, level.mCameraForward->y, level.mCameraForward->z});
    if (!finite(direction) || dot(direction, direction) <= 0.5f) {
        // mCameraForward can be unset or degenerate; fall back to the camera matrices.
        if (perspective && !camera.viewMatrixStack->stack->empty()) {
            auto const viewProjection = ::glm::dmat4{projection} * ::glm::dmat4{game::compat::cameraViewMatrix(camera)};
            if (auto const forward = keyframe::unprojectDirection(viewProjection, 0.0, 0.0)) {
                direction = ::glm::vec3{forward->x, forward->y, forward->z};
            }
        }
    }
    if (!finite(position) || !finite(direction) || dot(direction, direction) <= 0.5f) return;
    auto const  projectedFov = perspective ? keyframe::fovYFromProjection(projection) : std::nullopt;
    float const fov =
        projectedFov
            ? *projectedFov
            : (std::isfinite(camera.mFov) && camera.mFov > 1.0f && camera.mFov < 179.0f ? camera.mFov : 70.0f);
    keyframe::CameraRenderState state{
        position.x,
        position.y,
        position.z,
        std::atan2(-direction.x, direction.z) / RadiansPerDegree,
        std::asin(std::clamp(-direction.y, -1.0f, 1.0f)) / RadiansPerDegree,
        0.0f,
        fov,
    };
    std::scoped_lock lock(gRendererCameraMutex);
    gRendererCameraState = state;
}

LL_TYPE_INSTANCE_HOOK(
    ReplayCameraSetupHook,
    ll::memory::HookPriority::Lowest,
    LevelRendererPlayer,
    &LevelRendererPlayer::setupCamera,
    void,
    mce::Camera& camera,
    float        partialTick
) {
    origin(camera, partialTick);

    auto& level = *static_cast<LevelRendererPlayer*>(this);
    struct RendererCameraPublisher {
        LevelRendererPlayer const& level;
        mce::Camera&               camera;
        ~RendererCameraPublisher() noexcept { publishRendererCameraState(level, camera); }
    } const publishRendererCamera{level, camera};

    auto const context = keyframe::currentCameraTimelineRenderContext();
    if (context) {
        // Timeline cameras bypass vanilla observer interpolation.
        if (context->source == keyframe::CameraTimelineSource::Export) {
            (void)applyCameraEcs(*context);
            if (context->sample && finite(context->sample->state) && !exportNeedsRoll(context->sample->state)) return;
        }
        (void)applyTimelineCamera(level, camera, *context);
        return;
    }

    // Following leaves the view to the camera components, like the export; rewriting the cameras here drops geometry.
    if (gFollowCamera) return;

    if (gParkedObserverCamera) {
        if (observerStillParked()) {
            applyObserverCamera(*static_cast<LevelRendererPlayer*>(this), camera, *gParkedObserverCamera);
        } else {
            gParkedObserverCamera.reset();
        }
    }
}

struct PendingViewRenderObject {
    enum class Mode {
        Passthrough,
        NonExport,
        Export,
    };
    Mode                                        mode{Mode::Passthrough};
    keyframe::CameraTimelineRenderContextHandle context;
    ::glm::vec3                                 position{};
    CameraBasis                                 basis{};
    bool                                        rolled{};
};

thread_local std::vector<PendingViewRenderObject> gPendingViewRenderObjects;

void beforeCreateViewRenderObject(LevelRendererPlayer& level) {
    auto const context = keyframe::currentCameraTimelineRenderContext();
    if (!context || context->source != keyframe::CameraTimelineSource::Export) {
        if (gFollowCamera) applyFollowCameraEcs(*gFollowCamera);
        gPendingViewRenderObjects.push_back(
            PendingViewRenderObject{
                PendingViewRenderObject::Mode::NonExport,
                context,
            }
        );
        return;
    }
    if (!context->sample) {
        logMissingSample(*context);
        gPendingViewRenderObjects.push_back(PendingViewRenderObject{PendingViewRenderObject::Mode::Passthrough});
        return;
    }

    auto const& sample = *context->sample;
    if (!finite(sample.state)) {
        gPendingViewRenderObjects.push_back(PendingViewRenderObject{PendingViewRenderObject::Mode::Passthrough});
        return;
    }

    auto const position = ::glm::vec3{sample.state.x, sample.state.y, sample.state.z};
    auto const basis    = basisFromState(sample.state);
    if (!finite(position) || !finite(basis.right) || !finite(basis.up) || !finite(basis.forward)) {
        gPendingViewRenderObjects.push_back(PendingViewRenderObject{PendingViewRenderObject::Mode::Passthrough});
        return;
    }

    auto& worldCamera  = level.mWorldSpaceCamera.get();
    auto  client       = playback::game::clientInstance();
    auto* clientCamera = client ? &client->getCamera() : nullptr;

    bool const rolled = exportNeedsRoll(sample.state);
    (void)applyCameraEcs(*context);
    if (rolled) {
        writeCameraSpaces({clientCamera, nullptr}, worldCamera, position, basis);
        writeLevelCameraPose(level, position, basis);
    }

    gPendingViewRenderObjects.push_back(
        PendingViewRenderObject{
            PendingViewRenderObject::Mode::Export,
            context,
            position,
            basis,
            rolled,
        }
    );
}

void afterCreateViewRenderObject(LevelRendererPlayer& level, ::ViewRenderObject* viewRenderObject) {
    if (gPendingViewRenderObjects.empty()) return;
    auto pending = std::move(gPendingViewRenderObjects.back());
    gPendingViewRenderObjects.pop_back();

    if (pending.mode == PendingViewRenderObject::Mode::Passthrough) return;

    if (pending.mode == PendingViewRenderObject::Mode::NonExport) {
        if (gFollowCamera) (void)applyFollowCameraEcs(*gFollowCamera);
        // Without a timeline camera the vanilla observer owns the view, so publish it here.
        if (!pending.context && keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Preview)) {
            auto client = playback::game::clientInstance();
            publishRenderCameraProjection(
                level.mWorldSpaceCamera.get(),
                client ? &client->getCamera() : nullptr,
                std::nullopt,
                std::nullopt
            );
        } else if (!pending.context) {
            std::scoped_lock lock(gRendererCameraMutex);
            if (gRenderCameraProjection) gRenderCameraProjection->sampledState.reset();
        }
        return;
    }

    if (!viewRenderObject || !pending.context || !pending.context->sample) return;

    auto const& context      = pending.context;
    auto const& sample       = *context->sample;
    auto const& position     = pending.position;
    auto const& basis        = pending.basis;
    bool const  rolled       = pending.rolled;
    auto&       worldCamera  = level.mWorldSpaceCamera.get();
    auto        client       = playback::game::clientInstance();
    auto*       clientCamera = client ? &client->getCamera() : nullptr;
    auto&       view         = viewRenderObject->mViewData.get();

    (void)applyCameraEcs(*context);
    if (rolled) {
        writeCameraSpaces({clientCamera, nullptr}, worldCamera, position, basis);
        writeLevelCameraPose(level, position, basis);
        view.mCameraPos       = position;
        view.mCameraTargetPos = position;
    }

    bool const firstPerson = sample.mode == state::editing::model::CameraKeyframeMode::FirstPerson;
    bool       verified    = vanillaViewReachedSample(level, position, basis, firstPerson)
                 && maxError(view.mCameraPos.get(), position) <= PositionTolerance;
    if (rolled) {
        auto const  worldCheck = verifyCamera(worldCamera, position, basis);
        float const levelPositionError =
            std::max(maxError(level.mCameraPos.get(), position), maxError(level.mCameraTargetPos.get(), position));
        float const levelDirectionError = maxError(
            normalized({level.mCameraForward->x, level.mCameraForward->y, level.mCameraForward->z}),
            basis.forward
        );
        float const viewPositionError =
            std::max(maxError(view.mCameraPos.get(), position), maxError(view.mCameraTargetPos.get(), position));
        bool const nausea = visuals::isReplayNauseaDistortionActive();
        verified          = worldCheck.publicPositionError <= PositionTolerance
                && worldCheck.publicDirectionError <= DirectionTolerance
                && worldCheck.viewPositionError <= PositionTolerance
                && (nausea || worldCheck.viewDirectionError <= DirectionTolerance)
                && levelPositionError <= PositionTolerance && levelDirectionError <= DirectionTolerance
                && viewPositionError <= PositionTolerance;
    }

    if (verified && context->appliedFlag) context->appliedFlag->store(true, std::memory_order_release);

    auto&      failureFlag = gFinalViewFailureLogged[sourceIndex(context->source)];
    bool const logFailure  = !verified && !failureFlag.exchange(true, std::memory_order_acq_rel);
    if (logFailure) {
        ports::logError(
            "Camera sample did not reach the final ViewRenderObject (source={}, token={}, frame={})",
            sourceName(context->source),
            context->renderToken,
            context->frameIndex
        );
    }
}

template <typename T>
concept HasGetFovWithoutGameplay = requires(T const& player) {
    { player.getFovWithoutGameplay() } -> std::same_as<float>;
};

template <typename T = ::LevelRendererPlayer>
struct ReplayCameraFovWithoutGameplayLegacyHook
: game::
      MemberHookBase<ReplayCameraFovWithoutGameplayLegacyHook<T>, T, ll::memory::HookPriority::Lowest, float() const> {
    using Base = game::
        MemberHookBase<ReplayCameraFovWithoutGameplayLegacyHook<T>, T, ll::memory::HookPriority::Lowest, float() const>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::getFovWithoutGameplay; }

    float detour() const {
        float const native = this->origin();
        if (auto const overrideFov = resolveOverrideFovDegrees()) return *overrideFov;
        return native;
    }
};

template <typename T = ::CameraAPI>
struct ReplayCameraFovWithoutGameplayCameraApiHook : game::MemberHookBase<
                                                         ReplayCameraFovWithoutGameplayCameraApiHook<T>,
                                                         T,
                                                         ll::memory::HookPriority::Lowest,
                                                         ::std::optional<float>() const> {
    using Base = game::MemberHookBase<
        ReplayCameraFovWithoutGameplayCameraApiHook<T>,
        T,
        ll::memory::HookPriority::Lowest,
        ::std::optional<float>() const>;

    static constexpr typename Base::OriginFn identifier() noexcept { return &T::$tryGetFOV; }

    ::std::optional<float> detour() const {
        auto const native = this->origin();
        if (!native) return native;
        if (auto const overrideFov = resolveOverrideFovDegrees()) {
            return ::std::optional<float>{*overrideFov * RadiansPerDegree};
        }
        return native;
    }
};

template <typename PlayerT = ::LevelRendererPlayer, typename CameraApiT = ::CameraAPI>
bool hookFovWithoutGameplay(bool enable) {
    if constexpr (HasGetFovWithoutGameplay<PlayerT>) {
        return enable ? ReplayCameraFovWithoutGameplayLegacyHook<PlayerT>::hook() == 0
                      : ReplayCameraFovWithoutGameplayLegacyHook<PlayerT>::unhook();
    } else {
        return enable ? ReplayCameraFovWithoutGameplayCameraApiHook<CameraApiT>::hook() == 0
                      : ReplayCameraFovWithoutGameplayCameraApiHook<CameraApiT>::unhook();
    }
}

#if defined(_WIN32)
LL_TYPE_INSTANCE_HOOK(
    ReplayCameraViewRenderObjectHook,
    ll::memory::HookPriority::Lowest,
    LevelRendererPlayer,
    ll::memory::unchecked(&LevelRendererPlayer::createViewRenderObject),
    ::ViewRenderObject*,
    ::ViewRenderObject* renderObject,
    ::ScreenContext&    screenContext,
    ::SubClientId       clientSubId
) {
    beforeCreateViewRenderObject(*this);
    auto* result = origin(renderObject, screenContext, clientSubId);
    afterCreateViewRenderObject(*this, result);
    return result;
}
#else
LL_TYPE_INSTANCE_HOOK(
    ReplayCameraViewRenderObjectHook,
    ll::memory::HookPriority::Lowest,
    LevelRendererPlayer,
    &LevelRendererPlayer::createViewRenderObject,
    ::ViewRenderObject,
    ::ScreenContext& screenContext,
    ::SubClientId    clientSubId
) {
    beforeCreateViewRenderObject(*this);
    auto result = origin(screenContext, clientSubId);
    afterCreateViewRenderObject(*this, &result);
    return result;
}
#endif

} // namespace

bool hookCameraRender(bool enable) {
    struct HookState {
        bool frameScope{};
        bool submitFrame{};
        bool fov{};
        bool fovWithoutGameplay{};
        bool setupCamera{};
        bool finalView{};
    };
    static HookState state;

    auto removeAll = [&] {
        gInstalled.store(false, std::memory_order_release);
        gParkedObserverCamera.reset();
        gPausedFov.reset();
        gPausedAppliedPose.reset();
        {
            std::scoped_lock lock(gRendererCameraMutex);
            gRendererCameraState.reset();
            gRenderCameraProjection.reset();
            gSubmittedCameraProjection.reset();
            gFrameProjections   = {};
            gNextProjectionSlot = 0;
            gNextConsumeSlot    = 0;
        }
        keyframe::clearCameraTimelineRenderContext(keyframe::CameraTimelineSource::Preview);
        setPreviewSubjectHidden(false);
        if (state.finalView && ReplayCameraViewRenderObjectHook::unhook()) state.finalView = false;
        if (state.setupCamera && ReplayCameraSetupHook::unhook()) state.setupCamera = false;
        if (state.fovWithoutGameplay && hookFovWithoutGameplay(false)) state.fovWithoutGameplay = false;
        if (state.fov && ReplayCameraFovHook::unhook()) state.fov = false;
        if (state.submitFrame && ReplayCameraSubmitFrameHook::unhook()) state.submitFrame = false;
        if (state.frameScope && ReplayCameraFrameScopeHook::unhook()) state.frameScope = false;
        return !state.frameScope && !state.submitFrame && !state.fov && !state.fovWithoutGameplay && !state.setupCamera
            && !state.finalView;
    };

    if (!enable) return removeAll();

    for (auto& flag : gMissingSampleLogged) flag.store(false, std::memory_order_release);
    for (auto& flag : gApplicationFailureLogged) flag.store(false, std::memory_order_release);
    for (auto& flag : gFinalViewFailureLogged) flag.store(false, std::memory_order_release);
    for (auto& flag : gCameraEcsFailureLogged) flag.store(false, std::memory_order_release);
    gPreviewFrameSerial.store(0, std::memory_order_release);
    gParkedObserverCamera.reset();
    {
        std::scoped_lock lock(gRendererCameraMutex);
        gRendererCameraState.reset();
    }
    keyframe::setPreviewCameraApplied(false);
    keyframe::clearCameraTimelineRenderContext(keyframe::CameraTimelineSource::Preview);

    if (!state.frameScope) state.frameScope = ReplayCameraFrameScopeHook::hook() == 0;
    if (!state.submitFrame) state.submitFrame = ReplayCameraSubmitFrameHook::hook() == 0;
    if (!state.fov) state.fov = ReplayCameraFovHook::hook() == 0;
    if (!state.fovWithoutGameplay) state.fovWithoutGameplay = hookFovWithoutGameplay(true);
    if (!state.setupCamera) state.setupCamera = ReplayCameraSetupHook::hook() == 0;
    if (!state.finalView) state.finalView = ReplayCameraViewRenderObjectHook::hook() == 0;

    bool const installed = state.frameScope && state.submitFrame && state.fov && state.fovWithoutGameplay
                        && state.setupCamera && state.finalView;
    gInstalled.store(installed, std::memory_order_release);
    if (!installed) {
        bool const frameScope         = state.frameScope;
        bool const submitFrame        = state.submitFrame;
        bool const fov                = state.fov;
        bool const fovWithoutGameplay = state.fovWithoutGameplay;
        bool const setupCamera        = state.setupCamera;
        bool const finalView          = state.finalView;
        bool const rolledBack         = removeAll();
        ports::logError(
            "Unable to install camera render hooks (frameScope={}, fov={}, fovWithoutGameplay={}, setupCamera={}, "
            "finalView={}, submitFrame={}, rollback={})",
            frameScope,
            fov,
            fovWithoutGameplay,
            setupCamera,
            finalView,
            submitFrame,
            rolledBack
        );
        return false;
    }
    ports::logDebug("Camera render hooks installed");
    return true;
}

bool isCameraRenderInstalled() { return gInstalled.load(std::memory_order_acquire); }

std::optional<keyframe::CameraRenderState> currentRendererCameraState() {
    std::scoped_lock lock(gRendererCameraMutex);
    return gRendererCameraState;
}

std::optional<RenderCameraProjection> currentRenderCameraProjection() {
    std::scoped_lock lock(gRendererCameraMutex);
    if (!gInstalled.load(std::memory_order_acquire)) return std::nullopt;
    // Prefer the projection tagged to the presented frame; otherwise the latest published one is at most a frame old.
    return gSubmittedCameraProjection ? gSubmittedCameraProjection : gRenderCameraProjection;
}

void useSubmittedCameraProjection(bgfx::Frame const*) {
    std::scoped_lock lock(gRendererCameraMutex);
    if (gNextConsumeSlot == gNextProjectionSlot) return;
    // Skip whatever the producer already overwrote so the oldest live entry is consumed next.
    if (gNextProjectionSlot - gNextConsumeSlot > gFrameProjections.size()) {
        gNextConsumeSlot = gNextProjectionSlot - gFrameProjections.size();
    }
    auto& slot = gFrameProjections[gNextConsumeSlot++ % gFrameProjections.size()];
    if (slot) gSubmittedCameraProjection = slot;
    slot.reset();
}

} // namespace playback::editor::graphics

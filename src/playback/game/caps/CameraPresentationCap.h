#pragma once
#include "playback/game/System.h"
#include "playback/core/model/SceneVisibility.h"
#include "playback/core/recording/CaptureValues.h"

#include <optional>
#include <utility>

namespace playback::core::replay {
enum class ReplayWeatherMode : std::uint8_t;
}

namespace playback::game {
using CameraPose = core::recording::CameraPose;
using PlayerPose = core::recording::LivePoseSample;
enum class CameraMode : std::uint8_t { NativeFree, Override, FollowThirdPerson, ExportDriven };
enum class ClearCameraMode : std::uint8_t {
    ParkAtPose = 0,
    PreserveLiveUserInput,
    RestoreAndCancel,
};
struct CameraState {
    CameraMode mode{CameraMode::NativeFree};
    std::optional<CameraPose> pose;
    bool thirdPerson{};
    ClearCameraMode clearMode{ClearCameraMode::ParkAtPose};
};
struct ObserverState {
    std::optional<std::int64_t> subjectActorId;
    std::uint64_t               followedRuntimeId{};
    bool                        followActive{}, followingRecorder{}, mirrorSkin{}, mirrorHud{};
    std::optional<int>          recordedHotbarSlot{};
};

// Restore only selections we still own. Native inventory updates can replace them between presentations.
class RecorderHotbarOverride {
    int mSaved{-1};
    int mWritten{-1};

public:
    template <class Select>
    bool sync(int live, std::optional<int> requested, Select select) {
        if (live != mWritten) mWritten = -1;
        if (!requested) {
            if (mWritten >= 0 && live != mSaved && !select(mSaved)) return false;
            mWritten = -1;
            return true;
        }
        if (live < 0 || live > 8 || *requested < 0 || *requested > 8) return false;
        if (live == *requested) return true;
        if (!select(*requested)) return false;
        if (mWritten < 0) mSaved = live;
        mWritten = *requested;
        return true;
    }
};

struct VisibilityState {
    core::model::SceneVisibility scene;
    std::vector<std::uint64_t> hiddenRuntimeIds;
    bool hideSubject{}, hideHud{}, firstPersonHandsVisible{true}, pauseParticleAging{}, screenPreview{};
};
struct EnvironmentState {
    std::optional<std::int32_t> timeOfDay;
    std::optional<float> rainLevel, lightningLevel, partialTickOverride;
    std::optional<core::model::Vec3> solidSkyColor;
    bool disableFog{}, stopDaylightCycle{}, lockWeather{};
    core::replay::ReplayWeatherMode weatherMode{}; // Recorded
};
struct SubjectHandPass {
    WorldGuard                  guard;
    std::optional<std::int64_t> subjectActorId;
    std::uint64_t               followedRuntimeId;
    bool                        followingRecorder, mirrorSkin, mirrorHud;
    bool                        operator==(SubjectHandPass const&) const = default;
};
struct Presentation {
    CameraState camera;
    ObserverState observer;
    VisibilityState visibility;
    EnvironmentState environment;

    [[nodiscard]] std::optional<SubjectHandPass> subjectHandPass(WorldGuard guard) const noexcept {
        auto const& o = observer;
        if (!o.followActive || camera.thirdPerson || !visibility.firstPersonHandsVisible
            || (!o.subjectActorId && !o.followedRuntimeId))
            return std::nullopt;
        return SubjectHandPass{
            guard,
            o.subjectActorId,
            o.followedRuntimeId,
            o.followingRecorder,
            o.mirrorSkin,
            o.mirrorHud
        };
    }
};
struct RenderedCamera {
    CameraPose pose;
    std::optional<CameraPose> sleepingView;
    bool foreignCamera{};
    std::uint64_t frameIndex{};
};
struct ScreenRect { float x{}, y{}, width{}, height{}; };
struct InputAuthorityState {
    bool showMovementControls{true}, consumeAllInput{}, focused{true};
    CameraMode cameraMode{CameraMode::NativeFree};
    std::vector<ScreenRect> uiHitRects, passthroughExclusions;
};

class ICameraPresentationCap {
public:
    virtual ~ICameraPresentationCap() = default;
    [[nodiscard]] virtual Status applyPresentation(WorldGuard, Presentation const&) = 0;
    [[nodiscard]] virtual Result<PlayerPose> readPlayerPose(WorldGuard) = 0;
    [[nodiscard]] virtual Result<RenderedCamera> readRenderedCamera(WorldGuard) = 0;
    [[nodiscard]] virtual Result<float> readRenderedFov(WorldGuard, std::uint64_t frameIndex) = 0;
    [[nodiscard]] virtual Status setObserverFeet(WorldGuard, core::model::Vec3 feet, float yaw, float pitch) = 0;
    [[nodiscard]] virtual Result<Ticket> setServerObserverFeet(
        WorldGuard, core::model::Vec3 feet, float yaw, float pitch, std::function<void(Status)> completion
    ) = 0;
    [[nodiscard]] virtual Status resetMovementCorrection(WorldGuard) = 0;
    [[nodiscard]] virtual Status setInputAuthority(InputAuthorityState const&) = 0;
    [[nodiscard]] virtual Status clearParticles(WorldGuard) = 0;
};

[[nodiscard]] ICameraPresentationCap& cameraPresentationCap(Context&) noexcept;

namespace view {
[[nodiscard]] inline Status applyPresentation(Context& ctx, WorldGuard guard, Presentation const& presentation) {
    return cameraPresentationCap(ctx).applyPresentation(guard, presentation);
}
[[nodiscard]] inline Result<PlayerPose> readPlayerPose(Context& ctx, WorldGuard guard) {
    return cameraPresentationCap(ctx).readPlayerPose(guard);
}
[[nodiscard]] inline Result<RenderedCamera> readRenderedCamera(Context& ctx, WorldGuard guard) {
    return cameraPresentationCap(ctx).readRenderedCamera(guard);
}
[[nodiscard]] inline Result<float> readRenderedFov(Context& ctx, WorldGuard guard, std::uint64_t frameIndex) {
    return cameraPresentationCap(ctx).readRenderedFov(guard, frameIndex);
}
[[nodiscard]] inline Status setObserverFeet(Context& ctx, WorldGuard guard, core::model::Vec3 feet, float yaw, float pitch) {
    return cameraPresentationCap(ctx).setObserverFeet(guard, feet, yaw, pitch);
}
[[nodiscard]] inline Result<Ticket> setServerObserverFeet(
    Context& ctx, WorldGuard guard, core::model::Vec3 feet, float yaw, float pitch, std::function<void(Status)> completion
) {
    return cameraPresentationCap(ctx).setServerObserverFeet(guard, feet, yaw, pitch, std::move(completion));
}
[[nodiscard]] inline Status resetMovementCorrection(Context& ctx, WorldGuard guard) {
    return cameraPresentationCap(ctx).resetMovementCorrection(guard);
}
[[nodiscard]] inline Status setInputAuthority(Context& ctx, InputAuthorityState const& state) {
    return cameraPresentationCap(ctx).setInputAuthority(state);
}
[[nodiscard]] inline Status clearParticles(Context& ctx, WorldGuard guard) {
    return cameraPresentationCap(ctx).clearParticles(guard);
}
}
}

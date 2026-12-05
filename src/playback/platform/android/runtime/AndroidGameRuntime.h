#pragma once

#include "playback/platform/android/runtime/AndroidGameAnchors.h"
#include "playback/state/EditorState.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <vector>

namespace playback::platform::android {

struct AndroidLivePose {
    float x{0.0f};
    float y{70.0f};
    float z{0.0f};
    float yaw{0.0f};
    float pitch{0.0f};
    float fov{70.0f};
    bool  valid{false};
};

struct AndroidRuntimeStatus {
    bool        anchorsResolved{false};
    bool        updateHooked{false};
    bool        levelTickHooked{false};
    bool        packetHooked{false};
    bool        mscTickHooked{false};
    bool        hasClient{false};
    bool        hasScreenModel{false};
    bool        worldLaunchReady{false};
    bool        inWorld{false};
    std::string majorLine;
    std::string buildIdHex;
    std::string topScreen;
    uint64_t    updateTicks{0};
    uint64_t    levelTicks{0};
    uint64_t    observedPackets{0};
    double      anchorResolveMs{0.0};
};

// Manages live Android ARM64 runtime hooks against libminecraftpe.so using resolved anchors.
class AndroidGameRuntime {
public:
    using TickCallback = std::function<void(int tickDelta, uint32_t packetsDelta)>;

    static AndroidGameRuntime& instance();

    AndroidGameRuntime(AndroidGameRuntime const&)            = delete;
    AndroidGameRuntime& operator=(AndroidGameRuntime const&) = delete;
    AndroidGameRuntime(AndroidGameRuntime&&)                 = delete;
    AndroidGameRuntime& operator=(AndroidGameRuntime&&)      = delete;

    bool initialize();
    void shutdown();
    void waitForActiveDetours(int timeoutMs = 500) const noexcept;

    void setTickCallback(TickCallback cb);

    [[nodiscard]] AndroidRuntimeStatus       status() const;
    [[nodiscard]] AndroidGameAnchors const&  anchors() const noexcept;
    [[nodiscard]] bool                       isInWorld() const noexcept;
    [[nodiscard]] bool                       canLaunchReplayWorld() const noexcept;
    [[nodiscard]] bool                       isInServer() const noexcept;
    [[nodiscard]] bool                       isLeaveGameDone() const noexcept;
    [[nodiscard]] std::filesystem::path      worldsRootPath() const;
    [[nodiscard]] AndroidLivePose            readLivePose() const noexcept;
    [[nodiscard]] std::string                currentTopScreen() const;
    [[nodiscard]] std::string                currentMajorLine() const;

    void launchReplayWorldAsync(
        std::string                                     levelId,
        std::string                                     levelName,
        std::function<void(bool ok, std::string error)> onResult
    );
    void requestLeaveGameAsync();
    void deleteWorldAsync(
        std::string                  levelId,
        std::filesystem::path        worldsRoot,
        std::function<void(bool ok)> onDone = {}
    );

    void setCameraOverride(bool active, float x, float y, float z, float yaw, float pitch, float fov);
    void clearCameraOverride();

    void setThirdPerson(bool thirdPerson);
    void setSimPaused(bool paused);
    void setSimTimeScale(float scale);

    [[nodiscard]] std::vector<state::ViewportEntityView> queryWorldEntities() const;

    bool     onClientInstanceUpdate(void* ci, bool a, bool b);
    void     onLevelTick(void* level);
    void     onLoopbackSend(void* sender, void* packet);
    uint32_t onMinecraftScreenControllerTick(void* controller);

private:
    AndroidGameRuntime();
    ~AndroidGameRuntime();

    struct HookOwner;

    struct CameraOverrideState {
        bool  active{false};
        float x{0.0f};
        float y{70.0f};
        float z{0.0f};
        float yaw{0.0f};
        float pitch{0.0f};
        float fov{70.0f};
    };

    void enqueueGameTask(std::function<void(void* ci)> fn);
    void drainGameTasks(void* ci);
    void pollTopScreenName(void* ci);
    void captureWorldsBasePath(void* mg, AndroidGameAnchors const& anchors);

    std::unique_ptr<HookOwner> mHookOwner;

    mutable std::mutex mLifecycleMutex;
    bool               mInitialized{false};
    AndroidGameAnchors mAnchors{};
    AndroidGameAnchors mDetourAnchors{};
    int32_t            mCiSceneStackOff{-1};

    std::atomic<bool>     mStopping{false};
    std::atomic<int>      mActiveDetours{0};
    std::atomic<bool>     mUpdateHooked{false};
    std::atomic<bool>     mLevelTickHooked{false};
    std::atomic<bool>     mPacketHooked{false};
    std::atomic<bool>     mMscTickHooked{false};
    std::atomic<bool>     mHasWorldLaunchHooks{false};
    std::atomic<bool>     mInWorld{false};
    std::atomic<bool>     mInServer{false};
    std::atomic<bool>     mIsLeaveGameDone{true};
    std::atomic<bool>     mWorldsPathCaptured{false};
    std::atomic<void*>    mClientInstance{nullptr};
    std::atomic<void*>    mScreenModel{nullptr};
    std::atomic<void*>    mOrigUpdate{nullptr};
    std::atomic<void*>    mOrigLevelTick{nullptr};
    std::atomic<void*>    mOrigLoopbackSend{nullptr};
    std::atomic<void*>    mOrigMscTick{nullptr};
    std::atomic<void*>    mMcDeleteFn{nullptr};
    std::atomic<uint64_t> mUpdateTicks{0};
    std::atomic<uint64_t> mLevelTicks{0};
    std::atomic<uint64_t> mObservedPackets{0};
    std::atomic<uint32_t> mPacketsSinceTick{0};

    mutable std::mutex mPoseMutex;
    AndroidLivePose    mLivePose{};

    mutable std::mutex  mOverrideMutex;
    std::atomic<bool>   mCameraOverrideActive{false};
    CameraOverrideState mCameraOverride{};

    mutable std::mutex    mScreenMutex;
    std::string           mTopScreen;

    mutable std::mutex    mWorldsPathMutex;
    std::filesystem::path mWorldsBasePath;

    std::mutex                        mTaskMutex;
    std::queue<std::function<void(void* ci)>> mGameTasks;

    std::mutex   mTickCallbackMutex;
    TickCallback mTickCallback;
};

} // namespace playback::platform::android

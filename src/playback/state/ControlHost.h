#pragma once

#include "playback/state/ControlContract.h"
#include "playback/state/ControlPlatformPort.h"
#include "playback/state/ControlSnapshot.h"

#include <atomic>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::control {

// Platform-agnostic control-plane host managing token lifecycle, loopback HTTP server,
// endpoint discovery file, bounded audit log, and lock-minimized CQRS snapshot publishing.
// Zero socket/OS headers and zero direct coupling to Replayer or EditorController.
class ControlHost {
public:
    struct Status {
        bool        running      = false;
        bool        debugEnabled = false;
        int         port         = 0;
        std::string address;
        std::string maskedToken;
        std::string lastError;
    };

    using SubmitCommandFn = std::function<void(playback::state::CommandEnvelope)>;
    using FindReceiptFn   = std::function<std::optional<playback::state::CommandReceipt>(std::string_view)>;
    using ReadUiTreeFn    = std::function<std::string()>;

    ControlHost(
        std::filesystem::path endpointFilePath,
        SubmitCommandFn       submitCommand,
        FindReceiptFn         findReceipt,
        ReadUiTreeFn          readUiTreeJson = {}
    );
    ~ControlHost();

    ControlHost(ControlHost const&)            = delete;
    ControlHost& operator=(ControlHost const&) = delete;
    ControlHost(ControlHost&&)                 = delete;
    ControlHost& operator=(ControlHost&&)      = delete;

    bool applyConfig(playback::state::ControlConfig const& cfg, std::string& outError);
    void stop() noexcept;

    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] int  boundPort() const noexcept;
    [[nodiscard]] bool isDebugEnabled() const noexcept;

    void publishSnapshot(std::shared_ptr<playback::state::ControlSnapshot const> snapshot);
    void setUiTreeReader(ReadUiTreeFn reader);
    void setMcpScriptPath(std::filesystem::path path);

    [[nodiscard]] Status      status() const;
    [[nodiscard]] std::string buildAiInstructions() const;
    [[nodiscard]] std::string buildMcpRegistrationCommand() const;

private:
    void stopLocked() noexcept;
    void setLastError(std::string error);

    std::filesystem::path mEndpointFilePath;
    SubmitCommandFn       mSubmitCommand;
    FindReceiptFn         mFindReceipt;

    // Lifecycle mutex serializes applyConfig()/stop(); never acquired by HTTP worker threads.
    struct RouterSlot;
    std::mutex                          mLifecycleMutex;
    std::unique_ptr<IControlHttpServer> mServer;
    std::shared_ptr<RouterSlot>         mActiveRouterSlot;
    std::shared_ptr<std::atomic<bool>>  mActiveStopFlag;

    std::atomic<bool> mRunning{false};
    std::atomic<int>  mBoundPort{0};
    std::atomic<bool> mDebugEnabled{false};

    mutable std::mutex       mStatusMutex;
    int                      mConfiguredPort = 0;
    std::string              mToken;
    std::vector<std::string> mScopes;
    std::string              mLastError;
    std::filesystem::path    mMcpScriptPath;

    // Leaf mutexes safe for concurrent access by game and HTTP worker threads.
    mutable std::mutex                                     mSnapshotMutex;
    std::shared_ptr<playback::state::ControlSnapshot const> mSnapshot;

    mutable std::mutex                                mAuditMutex;
    std::deque<playback::state::ControlAuditEntry>    mAuditEntries;

    mutable std::mutex mUiTreeMutex;
    ReadUiTreeFn       mUiTreeReader;
};

} // namespace playback::control

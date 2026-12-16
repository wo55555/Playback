#pragma once

#include "playback/platform/windows/io/ReplayResourcePacks.h"
#include "playback/ports/NativeRecordingPorts.h"

#include <memory>
#include <mutex>

namespace playback::platform::windows::recording {

class WindowsResourcePackSource final : public ports::IResourcePackSource {
public:
    void onRecordingStarted(std::filesystem::path const& stagingDir) override;
    void onSnapshotConfigurationPackets(std::vector<core::format::SerializedPacket> const& packets) override;
    void onRecordingAborted() override;
    void onPendingRecordingDiscarded() override;
    [[nodiscard]] ports::RecordingPackExportJob takePackExportJob() override;

private:
    std::mutex                                            mMutex;
    std::unique_ptr<playback::io::packs::PackEmbedWorker> mPackWorker;
};

} // namespace playback::platform::windows::recording

#include "WindowsResourcePackSource.h"

#include "playback/platform/windows/Playback.h"

#include <utility>

namespace playback::platform::windows::recording {

void WindowsResourcePackSource::onRecordingStarted(std::filesystem::path const& stagingDir) {
    std::lock_guard lock(mMutex);
    if (Playback::getInstance().getConfig().record.embedServerPacks) {
        mPackWorker = std::make_unique<io::packs::PackEmbedWorker>(stagingDir);
    } else {
        mPackWorker.reset();
    }
}

void WindowsResourcePackSource::onSnapshotConfigurationPackets(
    std::vector<core::format::SerializedPacket> const& packets
) {
    std::lock_guard lock(mMutex);
    if (!mPackWorker || packets.empty() || !Playback::getInstance().getConfig().record.embedServerPacks) return;
    auto snapshot = io::packs::collectServerPacks(packets);
    if (!snapshot.announced.empty()) mPackWorker->submit(std::move(snapshot));
}

void WindowsResourcePackSource::onRecordingAborted() {
    std::lock_guard lock(mMutex);
    if (mPackWorker) {
        mPackWorker->cancel();
        mPackWorker.reset();
    }
}

void WindowsResourcePackSource::onPendingRecordingDiscarded() { onRecordingAborted(); }

ports::RecordingPackExportJob WindowsResourcePackSource::takePackExportJob() {
    std::lock_guard lock(mMutex);
    bool const      completePacks = Playback::getInstance().getConfig().record.embedServerPacks;
    auto            worker        = std::shared_ptr<io::packs::PackEmbedWorker>(std::move(mPackWorker));
    return ports::RecordingPackExportJob{
        .finalizeStagedPacks =
            [worker, completePacks](std::filesystem::path const& stagingDir) mutable {
                if (worker) {
                    worker->finish();
                    worker.reset();
                }
                if (completePacks) (void)io::packs::completeServerPacks(stagingDir);
            },
        .writeResourcePacks =
            [](ports::IArchiveEntryWriter& writer, std::filesystem::path const& dir) {
                auto const stats = io::packs::writeReplayResourcePacks(writer, dir);
                return core::recording::ReplayResourcePackStats{stats.packs, stats.entries, stats.bytes};
            },
    };
}

} // namespace playback::platform::windows::recording

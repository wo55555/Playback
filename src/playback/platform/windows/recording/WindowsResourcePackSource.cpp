#include "WindowsResourcePackSource.h"

#include "playback/ports/PlatformHost.h"

#include <utility>

namespace playback::platform::windows::recording {
namespace {

bool embedServerPacks() {
    return ports::platformHost().withConfigLock([](auto const& cfg) { return cfg.record.embedServerPacks; });
}

} // namespace

void WindowsResourcePackSource::onRecordingStarted(std::filesystem::path const& stagingDir) {
    bool const      embed = embedServerPacks();
    std::lock_guard lock(mMutex);
    if (embed) {
        mPackWorker = std::make_unique<io::packs::PackEmbedWorker>(stagingDir);
    } else {
        mPackWorker.reset();
    }
}

void WindowsResourcePackSource::onSnapshotConfigurationPackets(
    std::vector<core::format::SerializedPacket> const& packets
) {
    if (packets.empty() || !embedServerPacks()) return;
    std::lock_guard lock(mMutex);
    if (!mPackWorker) return;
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
    bool const      completePacks = embedServerPacks();
    std::lock_guard lock(mMutex);
    auto            worker = std::shared_ptr<io::packs::PackEmbedWorker>(std::move(mPackWorker));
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

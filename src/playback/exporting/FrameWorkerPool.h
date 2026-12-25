#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace playback::exporting {

// Row-parallel helper for export pixel work; spawning threads per frame stalls the writer thread entirely.
class FrameWorkerPool {
public:
    explicit FrameWorkerPool(uint32_t workers);
    ~FrameWorkerPool();

    FrameWorkerPool(FrameWorkerPool const&)            = delete;
    FrameWorkerPool& operator=(FrameWorkerPool const&) = delete;

    // Splits [0, rows) across the pool and the calling thread, returning once every chunk has finished.
    void runRows(uint32_t rows, std::function<void(uint32_t, uint32_t)> const& body);

    // Call outside the loader lock and row callbacks. The next parallel run starts fresh workers.
    void shutdown();

    [[nodiscard]] uint32_t workerCount() const noexcept { return mWorkerCount; }

private:
    void workerLoop();

    uint32_t const           mWorkerCount;
    std::vector<std::thread> mThreads;
    // One body pointer is shared with the pool, so concurrent callers have to take turns.
    std::mutex                                     mRunMutex;
    std::mutex                                     mMutex;
    std::condition_variable                        mWake;
    std::condition_variable                        mDone;
    std::function<void(uint32_t, uint32_t)> const* mBody{};
    uint32_t                                       mRows{};
    uint32_t                                       mChunk{};
    uint32_t                                       mNextChunk{};
    uint32_t                                       mActive{};
    uint64_t                                       mGeneration{};
    bool                                           mStopping{};
};

[[nodiscard]] FrameWorkerPool& frameWorkerPool();
void                           shutdownSharedFrameWorkerPool();

} // namespace playback::exporting

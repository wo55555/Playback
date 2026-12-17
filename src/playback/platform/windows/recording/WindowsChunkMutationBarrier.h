#pragma once

#include "playback/platform/windows/game/compat/ClientLevelFwd.h"

#include <chrono>

namespace playback::platform::windows::recording {

class ChunkMutationBarrier {
public:
    class TickBoundaryGuard {
    public:
        TickBoundaryGuard(TickBoundaryGuard const&)            = delete;
        TickBoundaryGuard& operator=(TickBoundaryGuard const&) = delete;
        TickBoundaryGuard(TickBoundaryGuard&&)                 = delete;
        TickBoundaryGuard& operator=(TickBoundaryGuard&&)      = delete;

        ~TickBoundaryGuard() noexcept;

    private:
        friend class ChunkMutationBarrier;

        explicit TickBoundaryGuard(game::compat::ClientLevelT& level) noexcept;

        game::compat::ClientLevelT* mPreviousLevel{};
    };

    class CaptureGuard {
    public:
        CaptureGuard(CaptureGuard const&)            = delete;
        CaptureGuard& operator=(CaptureGuard const&) = delete;
        CaptureGuard(CaptureGuard&&)                 = delete;
        CaptureGuard& operator=(CaptureGuard&&)      = delete;

        ~CaptureGuard() noexcept;

        [[nodiscard]] explicit operator bool() const noexcept { return mAcquired; }

        [[nodiscard]] std::chrono::steady_clock::duration waited() const noexcept { return mWaited; }

    private:
        friend class ChunkMutationBarrier;

        CaptureGuard(bool acquired, std::chrono::steady_clock::duration waited) noexcept;

        void release() noexcept;

        bool                                mAcquired{};
        std::chrono::steady_clock::duration mWaited{};
    };

    [[nodiscard]] static TickBoundaryGuard enterTickBoundary(game::compat::ClientLevelT& level) noexcept;

    [[nodiscard]] static CaptureGuard capture(std::chrono::milliseconds timeout = std::chrono::milliseconds{2000});

    static void setActiveLevel(game::compat::ClientLevelT* level);
};

[[nodiscard]] bool hookChunkMutationBarrier(bool enable);

} // namespace playback::platform::windows::recording

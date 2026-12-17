#include "playback/platform/windows/WindowsWaveOutAudioOutput.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <mmsystem.h>

#include <array>
#include <cstdint>
#include <cstring>

#include "testing/test_framework.h"

namespace playback::platform::windows {
namespace {

using Output = WindowsWaveOutAudioOutput;
using Ops    = Output::WaveOutOps;

constexpr ports::PcmAudioSpec    SingleSlot{.framesPerBuffer = 2, .bufferCount = 1};
constexpr std::array<int16_t, 4> Samples{123, -456, 789, -1011};
constexpr std::array<int16_t, 4> Replacement{1, 2, 3, 4};

// The driver owns the original header and PCM addresses until unprepare succeeds.
struct FakeWaveOut {
    WAVEHDR*    header{};
    void const* pcm{};
    Ops::Result resetResult{MMSYSERR_NOERROR};
    Ops::Result unprepareResult{MMSYSERR_NOERROR};
    bool        shuttingDown{};
    int         shutdownChecks{};
    int         opens{};
    int         prepares{};
    int         writes{};
    int         resets{};
    int         unprepares{};
    int         closes{};

    void complete() { header->dwFlags = WHDR_PREPARED | WHDR_DONE; }

    bool intact(DWORD flags) const {
        return header && header->dwFlags == flags && header->dwUser == 42 && pcm && header->lpData == pcm
            && header->dwBufferLength == Samples.size() * sizeof(int16_t)
            && std::memcmp(pcm, Samples.data(), header->dwBufferLength) == 0;
    }

    Ops ops() {
        Ops api;
        api.open = [this](void** handle, Output::WaveOutFormat const&) {
            ++opens;
            *handle = this;
            return MMSYSERR_NOERROR;
        };
        api.prepareHeader = [this](void* handle, void* raw, uint32_t size) {
            ++prepares;
            EXPECT_EQ(handle, this);
            EXPECT_EQ(size, sizeof(WAVEHDR));
            EXPECT_EQ(header, nullptr);
            header          = static_cast<WAVEHDR*>(raw);
            pcm             = header->lpData;
            header->dwUser  = 42;
            header->dwFlags = WHDR_PREPARED;
            return MMSYSERR_NOERROR;
        };
        api.write = [this](void* handle, void* raw, uint32_t size) {
            ++writes;
            EXPECT_EQ(handle, this);
            EXPECT_EQ(raw, header);
            EXPECT_EQ(size, sizeof(WAVEHDR));
            header->dwFlags |= WHDR_INQUEUE;
            return MMSYSERR_NOERROR;
        };
        api.reset = [this](void* handle) {
            ++resets;
            EXPECT_EQ(handle, this);
            if (resetResult == MMSYSERR_NOERROR && header) complete();
            return resetResult;
        };
        api.unprepareHeader = [this](void* handle, void* raw, uint32_t size) {
            ++unprepares;
            EXPECT_EQ(handle, this);
            EXPECT_EQ(raw, header);
            EXPECT_EQ(size, sizeof(WAVEHDR));
            EXPECT_TRUE(intact(WHDR_PREPARED | WHDR_DONE));
            if (unprepareResult == MMSYSERR_NOERROR && header) {
                header->dwFlags &= ~WHDR_PREPARED;
                header           = nullptr;
            }
            return unprepareResult;
        };
        api.close = [this](void* handle) {
            ++closes;
            EXPECT_EQ(handle, this);
            EXPECT_EQ(header, nullptr);
            return MMSYSERR_NOERROR;
        };
        api.isProcessShuttingDown = [this] {
            ++shutdownChecks;
            return shuttingDown;
        };
        return api;
    }
};

TEST(WindowsWaveOutAudioOutputTest, StillPlayingPreventsSlotReuseAndCloseUntilUnprepareSucceeds) {
    FakeWaveOut driver;
    Output      output(driver.ops());
    ASSERT_TRUE(output.open(SingleSlot));
    ASSERT_TRUE(output.submitBuffer(Samples.data(), Samples.size()));
    ASSERT_NE(driver.header, nullptr);
    driver.complete();
    driver.unprepareResult = WAVERR_STILLPLAYING;
    output.reclaimCompleted();

    ASSERT_EQ(driver.unprepares, 1);
    ASSERT_EQ(output.quarantinedSlotCount(), 1u);
    EXPECT_EQ(output.inFlightCount(), 1u);
    EXPECT_EQ(output.availableSlotCount(), 0u);
    EXPECT_FALSE(output.submitBuffer(Replacement.data(), Replacement.size()));
    EXPECT_EQ(driver.prepares, 1);
    EXPECT_EQ(driver.writes, 1);
    EXPECT_TRUE(driver.intact(WHDR_PREPARED | WHDR_DONE));

    output.close();
    EXPECT_FALSE(output.isOpen());
    ASSERT_EQ(output.retiredDeviceCount(), 1u);
    EXPECT_EQ(driver.closes, 0);
    EXPECT_TRUE(driver.intact(WHDR_PREPARED | WHDR_DONE));

    int const attempts     = driver.unprepares;
    driver.unprepareResult = MMSYSERR_NOERROR;
    output.reclaimCompleted();
    EXPECT_EQ(driver.unprepares, attempts + 1);
    EXPECT_EQ(driver.closes, 1);
    EXPECT_EQ(output.retiredDeviceCount(), 0u);
}

TEST(WindowsWaveOutAudioOutputTest, FailedResetRetainsQueuedBufferAndDeviceUntilRetry) {
    FakeWaveOut driver;
    Output      output(driver.ops());
    ASSERT_TRUE(output.open(SingleSlot));
    ASSERT_TRUE(output.submitBuffer(Samples.data(), Samples.size()));
    driver.resetResult = MMSYSERR_ERROR;
    output.reset();

    EXPECT_EQ(driver.resets, 1);
    ASSERT_EQ(output.quarantinedSlotCount(), 1u);
    EXPECT_EQ(output.inFlightCount(), 1u);
    EXPECT_EQ(output.availableSlotCount(), 0u);
    EXPECT_FALSE(output.submitBuffer(Replacement.data(), Replacement.size()));
    EXPECT_EQ(driver.writes, 1);
    EXPECT_TRUE(driver.intact(WHDR_PREPARED | WHDR_INQUEUE));

    output.close();
    EXPECT_FALSE(output.isOpen());
    ASSERT_EQ(output.retiredDeviceCount(), 1u);
    EXPECT_EQ(driver.unprepares, 0);
    EXPECT_EQ(driver.closes, 0);
    EXPECT_TRUE(driver.intact(WHDR_PREPARED | WHDR_INQUEUE));

    driver.resetResult = MMSYSERR_NOERROR;
    output.close();
    EXPECT_EQ(driver.unprepares, 1);
    EXPECT_EQ(driver.closes, 1);
    EXPECT_EQ(output.retiredDeviceCount(), 0u);
}

TEST(WindowsWaveOutAudioOutputTest, NormalDestructorReturnsQueuedBufferBeforeClose) {
    FakeWaveOut driver;
    {
        Output output(driver.ops());
        ASSERT_TRUE(output.open(SingleSlot));
        ASSERT_TRUE(output.submitBuffer(Samples.data(), Samples.size()));
    }
    EXPECT_EQ(driver.resets, 1);
    EXPECT_EQ(driver.unprepares, 1);
    EXPECT_EQ(driver.closes, 1);
}

void expectNoTeardown(bool abandon) {
    FakeWaveOut driver;
    {
        Output output(driver.ops());
        ASSERT_TRUE(output.open(SingleSlot));
        ASSERT_TRUE(output.submitBuffer(Samples.data(), Samples.size()));
        ASSERT_EQ(output.inFlightCount(), 1u);
        if (abandon) {
            output.abandonForAbruptExit();
        } else {
            driver.shuttingDown = true;
        }
    }
    EXPECT_EQ(driver.shutdownChecks, abandon ? 0 : 1);
    EXPECT_EQ(driver.opens, 1);
    EXPECT_EQ(driver.prepares, 1);
    EXPECT_EQ(driver.writes, 1);
    EXPECT_EQ(driver.resets, 0);
    EXPECT_EQ(driver.unprepares, 0);
    EXPECT_EQ(driver.closes, 0);
}

TEST(WindowsWaveOutAudioOutputTest, AbandonedDestructorSkipsWinMM) { expectNoTeardown(true); }

TEST(WindowsWaveOutAudioOutputTest, DllShutdownDestructorSkipsWinMM) { expectNoTeardown(false); }

} // namespace
} // namespace playback::platform::windows

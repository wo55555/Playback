#pragma once

#include "playback/state/ControlContract.h"

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::state {

namespace detail {

class CanonicalHasher {
public:
    void feedByte(std::uint8_t value) noexcept {
        mHash ^= value;
        mHash *= kFnvPrime;
    }

    void feedBool(bool value) noexcept { feedByte(value ? 1u : 0u); }

    void feedU64(std::uint64_t value) noexcept {
        for (int shift = 0; shift < 64; shift += 8) {
            feedByte(static_cast<std::uint8_t>((value >> shift) & 0xffu));
        }
    }

    void feedU32(std::uint32_t value) noexcept { feedU64(value); }

    void feedI64(std::int64_t value) noexcept { feedU64(std::bit_cast<std::uint64_t>(value)); }

    void feedI32(std::int32_t value) noexcept { feedU64(std::bit_cast<std::uint32_t>(value)); }

    void feedFloat(float value) noexcept {
        if (std::isnan(value)) {
            feedU32(0x7fc00000u);
            return;
        }
        if (value == 0.0f) value = 0.0f;
        feedU32(std::bit_cast<std::uint32_t>(value));
    }

    void feedDouble(double value) noexcept {
        if (std::isnan(value)) {
            feedU64(0x7ff8000000000000ull);
            return;
        }
        if (value == 0.0) value = 0.0;
        feedU64(std::bit_cast<std::uint64_t>(value));
    }

    void feedString(std::string_view value) noexcept {
        feedU64(value.size());
        for (unsigned char ch : value) feedByte(ch);
    }

    void feedPath(std::filesystem::path const& path) {
        auto const u8 = path.generic_u8string();
        feedU64(u8.size());
        for (char8_t ch : u8) feedByte(static_cast<std::uint8_t>(ch));
    }

    template <typename T, typename FeedFn>
    void feedOptional(std::optional<T> const& opt, FeedFn&& feedFn) {
        feedBool(opt.has_value());
        if (opt.has_value()) feedFn(*opt);
    }

    template <typename T, typename FeedFn>
    void feedVector(std::vector<T> const& vec, FeedFn&& feedFn) {
        feedU64(vec.size());
        for (auto const& item : vec) feedFn(item);
    }

    [[nodiscard]] std::uint64_t finish() const noexcept { return mHash == 0 ? 1ull : mHash; }

private:
    static constexpr std::uint64_t kFnvOffset = 14695981039346656037ull;
    static constexpr std::uint64_t kFnvPrime  = 1099511628211ull;

    std::uint64_t mHash = kFnvOffset;
};

inline void feedVec2(CanonicalHasher& h, editing::model::Vec2 const& v) noexcept {
    h.feedFloat(v.x);
    h.feedFloat(v.y);
}

inline void feedVec3(CanonicalHasher& h, editing::model::Vec3 const& v) noexcept {
    h.feedFloat(v.x);
    h.feedFloat(v.y);
    h.feedFloat(v.z);
}

inline void feedExportSettings(CanonicalHasher& h, exporting::ExportSettings const& s) {
    h.feedPath(s.outputDirectory);
    h.feedString(s.outputName);
    h.feedI64(s.startTick);
    h.feedI64(s.endTick);
    h.feedI64(s.frameRate.numerator);
    h.feedI64(s.frameRate.denominator);
    h.feedByte(static_cast<std::uint8_t>(s.format));
    h.feedU32(s.resolutionX);
    h.feedU32(s.resolutionY);
    h.feedU32(s.ssaa);
    h.feedU32(s.warmupFrames);
    h.feedU32(s.extraRenders);
    h.feedByte(static_cast<std::uint8_t>(s.encodeSpeed));
    h.feedOptional(s.videoCrf, [&](std::uint32_t crf) { h.feedU32(crf); });
    h.feedByte(static_cast<std::uint8_t>(s.container));
    h.feedByte(static_cast<std::uint8_t>(s.videoCodec));
    h.feedByte(static_cast<std::uint8_t>(s.encoder));
    h.feedByte(static_cast<std::uint8_t>(s.quality));
    h.feedBool(s.transparentBackground);
    h.feedBool(s.audio);
    h.feedBool(s.externalAudio);
    h.feedBool(s.audioStereo);
    h.feedByte(static_cast<std::uint8_t>(s.audioCodec));
    h.feedU32(s.audioBitrateKbps);
    h.feedBool(s.hideHud);
    h.feedByte(static_cast<std::uint8_t>(s.rangeMode));
    h.feedVector(s.selectedClipIds, [&](std::string const& clipId) { h.feedString(clipId); });
    h.feedBool(s.timelapse);
    h.feedU32(s.timelapseIntervalMs);
}

inline void feedCameraKeyframe(CanonicalHasher& h, editing::model::CameraKeyframe const& kf) {
    feedVec3(h, kf.position);
    h.feedFloat(kf.yaw);
    h.feedFloat(kf.pitch);
    h.feedFloat(kf.roll);
    h.feedFloat(kf.fov);
    h.feedByte(static_cast<std::uint8_t>(kf.mode));
    h.feedByte(static_cast<std::uint8_t>(kf.interpolationType));
    feedVec2(h, kf.bezierCtrl1);
    feedVec2(h, kf.bezierCtrl2);
    h.feedString(kf.subject);
    h.feedBool(kf.ignoreClipSpeed);
    h.feedBool(kf.thirdPersonCustom);
    h.feedFloat(kf.thirdPersonDistance);
    h.feedFloat(kf.thirdPersonYaw);
    h.feedFloat(kf.thirdPersonPitch);
    h.feedFloat(kf.thirdPersonRoll);
    h.feedFloat(kf.thirdPersonFov);
    feedVec3(h, kf.thirdPersonOffset);
    h.feedBool(kf.thirdPersonFollowRotation);
    h.feedBool(kf.thirdPersonCollideBlocks);
    h.feedBool(kf.lookAtEnabled);
    h.feedString(kf.lookAtTarget);
    h.feedFloat(kf.lookAtOffsetY);
}

inline void feedSceneVisibility(CanonicalHasher& h, editing::model::SceneVisibility const& v) {
    h.feedVector(v.hiddenEntities, [&](std::string const& key) { h.feedString(key); });
    h.feedBool(v.hidePlayers);
    h.feedBool(v.hideSpectators);
    h.feedBool(v.hideHostileMobs);
    h.feedBool(v.hidePassiveMobs);
    h.feedBool(v.hideItemDrops);
    h.feedBool(v.hideXpOrbs);
    h.feedBool(v.hideProjectiles);
    h.feedBool(v.hideOtherEntities);
    h.feedBool(v.hideParticles);
}

} // namespace detail

[[nodiscard]] inline std::uint64_t
computeActionFingerprint(EditorAction const& action, std::optional<std::uint64_t> expectedRevision) {
    detail::CanonicalHasher h;
    h.feedOptional(expectedRevision, [&](std::uint64_t rev) { h.feedU64(rev); });
    h.feedI32(static_cast<std::int32_t>(action.type));
    h.feedI32(action.tick);
    h.feedI32(action.secondaryTick);
    h.feedPath(action.path);
    h.feedString(action.replayId);
    h.feedString(action.name);
    h.feedString(action.id);
    h.feedString(action.secondaryId);
    h.feedFloat(action.speed);
    h.feedFloat(action.speedValue);
    h.feedDouble(action.trimStartSeconds);
    h.feedDouble(action.durationSeconds);
    h.feedFloat(action.volume);
    h.feedFloat(action.orbitDeltaYaw);
    h.feedFloat(action.orbitDeltaPitch);
    h.feedFloat(action.orbitDeltaDistance);
    h.feedFloat(action.freeCamForward);
    h.feedFloat(action.freeCamRight);
    h.feedFloat(action.freeCamUp);
    h.feedFloat(action.freeCamDeltaYaw);
    h.feedFloat(action.freeCamDeltaPitch);
    h.feedI32(action.kind);
    h.feedBool(action.value);
    h.feedBool(action.muted);
    detail::feedVec3(h, action.position);
    detail::feedVec2(h, action.bezierCtrl1);
    detail::feedVec2(h, action.bezierCtrl2);
    h.feedOptional(action.exportSettings, [&](exporting::ExportSettings const& s) {
        detail::feedExportSettings(h, s);
    });
    h.feedVector(action.exportJobs, [&](QueuedExportJob const& job) {
        detail::feedExportSettings(h, job.settings);
        h.feedString(job.sceneId);
        h.feedString(job.label);
    });
    h.feedVector(action.replayIds, [&](std::string const& rid) { h.feedString(rid); });
    h.feedOptional(action.keyframe, [&](editing::model::CameraKeyframe const& kf) {
        detail::feedCameraKeyframe(h, kf);
    });
    h.feedOptional(action.shake, [&](editing::model::CameraShake const& shake) {
        h.feedI32(shake.startTick);
        h.feedI32(shake.endTick);
        h.feedFloat(shake.positionAmplitude);
        h.feedFloat(shake.rotationAmplitude);
        h.feedFloat(shake.frequency);
    });
    h.feedVector(action.keyframeRefs, [&](editing::model::KeyframeRef const& ref) {
        h.feedString(ref.cameraId);
        h.feedI32(ref.tick);
        h.feedOptional(ref.pose, [&](editing::model::CameraKeyframe const& kf) {
            detail::feedCameraKeyframe(h, kf);
        });
    });
    h.feedVector(action.clipCuts, [&](editing::model::SelectedClipCut const& cut) {
        h.feedString(cut.cameraId);
        h.feedI32(cut.startTick);
        h.feedI32(cut.endTick);
    });
    h.feedVector(action.ticks, [&](int tick) { h.feedI32(tick); });
    h.feedVector(action.entityKeys, [&](std::string const& key) { h.feedString(key); });
    h.feedOptional(action.visibility, [&](editing::model::SceneVisibility const& v) {
        detail::feedSceneVisibility(h, v);
    });
    h.feedU64(static_cast<std::uint64_t>(action.historySteps));
    h.feedBool(action.preserveLiveCameraInput);
    h.feedFloat(action.freeCamDeltaRoll);
    h.feedBool(action.freeCamResetRoll);
    return h.finish();
}

// Non-thread-safe command queue, idempotency cache, and bounded receipt ledger.
// Callers (EditorContext) serialize access with an external leaf mutex.
class CommandLedger {
public:
    static constexpr std::size_t kMaxReceipts           = 256;
    static constexpr std::size_t kMaxIdempotencyEntries = 256;

    // IETF Idempotency-Key draft-09 check order:
    //   1. Compute canonical fingerprint if envelope.payload_fingerprint == 0.
    //   2. Cache hit: mismatch -> Rejected 422, match -> replay cached receipt (no enqueue).
    //   3. In-flight hit: mismatch -> Rejected 422, match -> Rejected 409 (no enqueue).
    //   4. Record in-flight (when keyed) and enqueue.
    void submit(CommandEnvelope envelope, std::uint64_t currentRevision) {
        if (envelope.payload_fingerprint == 0) {
            envelope.payload_fingerprint = computeActionFingerprint(envelope.action, envelope.expected_revision);
        }

        if (!envelope.idempotency_key.empty()) {
            if (auto const cached = mIdempotencyCache.find(envelope.idempotency_key);
                cached != mIdempotencyCache.end()) {
                if (cached->second.fingerprint != envelope.payload_fingerprint) {
                    appendReceipt(makeRejectedReceipt(
                        std::move(envelope.request_id),
                        std::move(envelope.idempotency_key),
                        currentRevision,
                        kIdempotencyPayloadMismatch,
                        "Idempotency-Key was previously used with a different request payload."
                    ));
                    return;
                }
                auto replay       = cached->second.receipt;
                replay.request_id = std::move(envelope.request_id);
                if (!replay.request_id.empty() || !replay.idempotency_key.empty()) {
                    appendReceipt(std::move(replay));
                }
                return;
            }

            if (auto const inFlight = mInFlight.find(envelope.idempotency_key); inFlight != mInFlight.end()) {
                if (inFlight->second != envelope.payload_fingerprint) {
                    appendReceipt(makeRejectedReceipt(
                        std::move(envelope.request_id),
                        std::move(envelope.idempotency_key),
                        currentRevision,
                        kIdempotencyPayloadMismatch,
                        "Idempotency-Key is already in flight with a different request payload."
                    ));
                    return;
                }
                appendReceipt(makeRejectedReceipt(
                    std::move(envelope.request_id),
                    std::move(envelope.idempotency_key),
                    currentRevision,
                    kIdempotencyConflict,
                    "A request with the same Idempotency-Key is currently in flight."
                ));
                return;
            }

            mInFlight.emplace(envelope.idempotency_key, envelope.payload_fingerprint);
        }

        mPendingCommands.push_back(std::move(envelope));
    }

    [[nodiscard]] std::vector<EditorAction> takeActions() {
        std::vector<EditorAction> actions;
        actions.reserve(mPendingCommands.size());
        for (auto& cmd : mPendingCommands) {
            if (!cmd.idempotency_key.empty()) {
                mInFlight.erase(cmd.idempotency_key);
            }
            actions.push_back(std::move(cmd.action));
        }
        mPendingCommands.clear();
        return actions;
    }

    [[nodiscard]] std::vector<CommandEnvelope> takeCommands() {
        std::vector<CommandEnvelope> commands;
        commands.swap(mPendingCommands);
        return commands;
    }

    void releaseInFlight(std::string_view key) {
        if (key.empty() || mInFlight.empty()) return;
        mInFlight.erase(std::string(key));
    }

    // Erases key from mInFlight and records the receipt.
    // Only deterministic Executed receipts are cached for idempotent replay; Rejected receipts are never cached.
    void recordReceipt(CommandReceipt receipt, std::uint64_t fingerprint = 0) {
        if (!receipt.idempotency_key.empty()) {
            if (auto const it = mInFlight.find(receipt.idempotency_key); it != mInFlight.end()) {
                if (fingerprint == 0) fingerprint = it->second;
                mInFlight.erase(it);
            }
            if (receipt.status == CommandStatus::Executed) {
                cacheIdempotency(receipt, fingerprint);
            }
        }
        if (!receipt.request_id.empty() || !receipt.idempotency_key.empty()) {
            appendReceipt(std::move(receipt));
        }
    }

    [[nodiscard]] std::optional<CommandReceipt> findReceipt(std::string_view requestId) const {
        if (requestId.empty()) return std::nullopt;
        for (auto it = mReceipts.rbegin(); it != mReceipts.rend(); ++it) {
            if (it->request_id == requestId) return *it;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::vector<CommandReceipt> takeReceipts() {
        std::vector<CommandReceipt> receipts;
        receipts.reserve(mReceipts.size());
        for (auto& receipt : mReceipts) {
            receipts.push_back(std::move(receipt));
        }
        mReceipts.clear();
        return receipts;
    }

    void reset() {
        mPendingCommands.clear();
        mReceipts.clear();
        mIdempotencyCache.clear();
        mIdempotencyOrder.clear();
        mInFlight.clear();
    }

private:
    struct IdempotencyEntry {
        std::uint64_t  fingerprint = 0;
        CommandReceipt receipt;
    };

    static CommandReceipt makeRejectedReceipt(
        std::string      requestId,
        std::string      idempotencyKey,
        std::uint64_t    revision,
        std::string_view code,
        std::string      reason
    ) {
        return CommandReceipt{
            .request_id      = std::move(requestId),
            .idempotency_key = std::move(idempotencyKey),
            .status          = CommandStatus::Rejected,
            .revision        = revision,
            .error           = ControlError{
                .code          = std::string(code),
                .reason        = std::move(reason),
                .valid_options = {},
                .next_action   = "control.snapshot",
            },
        };
    }

    void appendReceipt(CommandReceipt receipt) {
        if (mReceipts.size() >= kMaxReceipts) {
            mReceipts.pop_front();
        }
        mReceipts.push_back(std::move(receipt));
    }

    void cacheIdempotency(CommandReceipt const& receipt, std::uint64_t fingerprint) {
        if (receipt.idempotency_key.empty() || receipt.status != CommandStatus::Executed) return;
        if (mIdempotencyCache.contains(receipt.idempotency_key)) return;
        while (mIdempotencyOrder.size() >= kMaxIdempotencyEntries) {
            mIdempotencyCache.erase(mIdempotencyOrder.front());
            mIdempotencyOrder.pop_front();
        }
        auto key = receipt.idempotency_key;
        mIdempotencyCache.emplace(key, IdempotencyEntry{.fingerprint = fingerprint, .receipt = receipt});
        mIdempotencyOrder.push_back(std::move(key));
    }

    std::vector<CommandEnvelope>                      mPendingCommands;
    std::deque<CommandReceipt>                        mReceipts;
    std::unordered_map<std::string, IdempotencyEntry> mIdempotencyCache;
    std::deque<std::string>                           mIdempotencyOrder;
    std::unordered_map<std::string, std::uint64_t>    mInFlight;
};

} // namespace playback::state

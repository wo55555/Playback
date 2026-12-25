#include "playback/core/replay/EntityPoseInterpolation.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace playback::core::replay {

namespace {

struct EntityRenderKeyHash {
    size_t operator()(EntityRenderKey const& key) const noexcept {
        return std::hash<uint64_t>{}((static_cast<uint64_t>(key.registryId) << 32U) | key.entityId);
    }
};

template <typename Sample>
struct Interval {
    int64_t previousTick{};
    int64_t currentTick{};
    Sample  previous{};
    Sample  current{};
};

using WalkSample = EntityWalkAnimationSample;

struct LocalViewInterval {
    EntityRenderKey              key{};
    int64_t                      tick{};
    std::vector<LocalViewSample> samples; // sorted by fraction, all inside (0, 1)
};

using PoseMap       = std::unordered_map<EntityRenderKey, Interval<EntityRenderPose>, EntityRenderKeyHash>;
using WalkMap       = std::unordered_map<EntityRenderKey, Interval<WalkSample>, EntityRenderKeyHash>;
using AttachmentMap = std::unordered_map<EntityRenderKey, ReplayRidingAttachment, EntityRenderKeyHash>;

bool finite(EntityRenderPosition const& value) noexcept {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

bool finite(EntityRenderPose const& value) noexcept {
    return finite(value.position) && std::isfinite(value.pitch) && std::isfinite(value.yaw)
        && std::isfinite(value.headYaw) && std::isfinite(value.bodyYaw);
}

bool finite(ReplayRidingAttachment const& value) noexcept {
    return finite(value.seatOffset) && std::isfinite(value.vehicleTickYaw);
}

bool sameAttachment(ReplayRidingAttachment const& left, ReplayRidingAttachment const& right) noexcept {
    return left.vehicleKey == right.vehicleKey && left.seatOffset.x == right.seatOffset.x
        && left.seatOffset.y == right.seatOffset.y && left.seatOffset.z == right.seatOffset.z
        && left.vehicleTickYaw == right.vehicleTickYaw;
}

// libc++ rejects atomic<shared_ptr> because shared_ptr is not trivially copyable.
// The slot holds a shared_ptr allocated on the heap; retire() deletes the previous one
// only after every load that observed it has copied it out.
template <typename T>
class Snapshot {
public:
    std::shared_ptr<T> load() const {
        std::scoped_lock lock(mMutex);
        auto*            raw = mSlot.load(std::memory_order_relaxed);
        return raw ? *raw : std::shared_ptr<T>{};
    }

    void store(std::shared_ptr<T> next) {
        auto*            incoming = next ? new std::shared_ptr<T>(std::move(next)) : nullptr;
        std::scoped_lock lock(mMutex);
        delete mSlot.exchange(incoming, std::memory_order_release);
    }

    ~Snapshot() { delete mSlot.load(std::memory_order_relaxed); }

    Snapshot()                           = default;
    Snapshot(Snapshot const&)            = delete;
    Snapshot& operator=(Snapshot const&) = delete;

private:
    std::atomic<std::shared_ptr<T>*> mSlot{nullptr};
    mutable std::mutex               mMutex;
};

template <typename Map>
void publishCopy(Snapshot<Map const>& slot, auto&& edit) {
    auto const current = slot.load();
    auto       next    = current ? std::make_shared<Map>(*current) : std::make_shared<Map>();
    edit(*next);
    slot.store(std::shared_ptr<Map const>(std::move(next)));
}

template <typename Sample, typename Blend>
Sample blendInterval(Interval<Sample> const& history, ReplaySampleTime const& sample, Blend&& blend) noexcept {
    auto const time = sample.value();
    if (time <= static_cast<long double>(history.previousTick)) return history.previous;
    if (time >= static_cast<long double>(history.currentTick) || history.currentTick <= history.previousTick) {
        return history.current;
    }
    float const amount = static_cast<float>(
        (time - static_cast<long double>(history.previousTick))
        / static_cast<long double>(history.currentTick - history.previousTick)
    );
    return blend(history.previous, history.current, amount);
}

EntityRenderPosition lerpPos(EntityRenderPosition const& a, EntityRenderPosition const& b, float amount) noexcept {
    return {std::lerp(a.x, b.x, amount), std::lerp(a.y, b.y, amount), std::lerp(a.z, b.z, amount)};
}

EntityRenderPose blendPose(EntityRenderPose const& previous, EntityRenderPose const& current, float amount) noexcept {
    return {
        lerpPos(previous.position, current.position, amount),
        interpolateAngle(previous.pitch, current.pitch, amount),
        interpolateAngle(previous.yaw, current.yaw, amount),
        interpolateAngle(previous.headYaw, current.headYaw, amount),
        interpolateAngle(previous.bodyYaw, current.bodyYaw, amount),
    };
}

EntityRenderPose samplePose(Interval<EntityRenderPose> const& history, ReplaySampleTime const& sample) noexcept {
    return blendInterval(history, sample, blendPose);
}

EntityWalkAnimationSample sampleWalk(Interval<WalkSample> const& history, ReplaySampleTime const& sample) noexcept {
    return blendInterval(history, sample, [](WalkSample const& previous, WalkSample const& current, float amount) {
        return WalkSample{
            std::lerp(previous.speed, current.speed, amount),
            std::lerp(previous.pos, current.pos, amount)
        };
    });
}

// Replaces the straight-line pitch and yaw with the recorded frames when the sample falls in their tick.
void applyLocalView(
    EntityRenderPose&                 pose,
    LocalViewInterval const*          view,
    EntityRenderKey const&            key,
    Interval<EntityRenderPose> const& history,
    ReplaySampleTime const&           sample
) noexcept {
    if (!view || !(view->key == key) || view->samples.empty()) return;
    int64_t const start  = std::max<int64_t>(0, view->tick - 1);
    float const   amount = static_cast<float>(sample.value() - static_cast<long double>(start));
    if (!(amount > 0.0f && amount < 1.0f)) return;

    float previousFraction = 0.0f;
    float previousPitch    = samplePose(history, ReplaySampleTime{start, 1}).pitch;
    float previousYaw      = samplePose(history, ReplaySampleTime{start, 1}).yaw;
    for (auto const& frame : view->samples) {
        if (amount <= frame.fraction) {
            float const local = (amount - previousFraction) / (frame.fraction - previousFraction);
            pose.pitch        = interpolateAngle(previousPitch, frame.pitch, local);
            pose.yaw          = interpolateAngle(previousYaw, frame.yaw, local);
            return;
        }
        previousFraction = frame.fraction;
        previousPitch    = frame.pitch;
        previousYaw      = frame.yaw;
    }
    auto const  to    = samplePose(history, ReplaySampleTime{view->tick, 1});
    float const local = (amount - previousFraction) / (1.0f - previousFraction);
    pose.pitch        = interpolateAngle(previousPitch, to.pitch, local);
    pose.yaw          = interpolateAngle(previousYaw, to.yaw, local);
}

CameraOffsetSample
blendCameraOffset(Interval<CameraOffsetSample> const& history, ReplaySampleTime const& sample) noexcept {
    return blendInterval(
        history,
        sample,
        [](CameraOffsetSample const& previous, CameraOffsetSample const& current, float amount) {
            // A zero FOV means the renderer had produced none yet and must not be blended in.
            float const fov =
                previous.fov > 0.0f && current.fov > 0.0f ? std::lerp(previous.fov, current.fov, amount) : current.fov;
            std::optional<EntityRenderPose> view       = current.view ? current.view : previous.view;
            float const                     viewWeight = previous.view && current.view ? 1.0f
                                                       : current.view                  ? amount
                                                       : previous.view                 ? 1.0f - amount
                                                                                       : 0.0f;
            if (previous.view && current.view) view = blendPose(*previous.view, *current.view, amount);
            return CameraOffsetSample{
                lerpPos(previous.offset, current.offset, amount),
                fov,
                view,
                viewWeight,
                std::lerp(previous.sleepTicks, current.sleepTicks, amount)
            };
        }
    );
}

std::optional<EntityRenderPosition> resolveRidingPosition(
    EntityRenderKey         key,
    PoseMap const&          poses,
    AttachmentMap const&    attachments,
    ReplaySampleTime const& sample
) noexcept {
    constexpr size_t              maxDepth = 16;
    ReplayRidingAttachment const* chain[maxDepth]{};
    size_t                        depth  = 0;
    EntityRenderKey               cursor = key;
    while (depth < maxDepth) {
        auto const it = attachments.find(cursor);
        if (it == attachments.end()) break;
        for (size_t i = 0; i < depth; ++i) {
            if (chain[i] == &it->second) return std::nullopt;
        }
        chain[depth++] = &it->second;
        cursor         = it->second.vehicleKey;
        if (cursor == key) return std::nullopt;
    }
    // A truncated chain has no root: fall back to the passenger's own pose.
    if (depth == 0 || (depth == maxDepth && attachments.contains(cursor))) return std::nullopt;
    auto const rootHistory = poses.find(cursor);
    if (rootHistory == poses.end()) return std::nullopt;

    auto                 rootPose = samplePose(rootHistory->second, sample);
    EntityRenderPosition pos      = rootPose.position;
    float                yaw      = rootPose.yaw;
    for (size_t i = depth; i > 0; --i) {
        auto const* att    = chain[i - 1];
        auto const rotated = rotateHorizontalOffset(att->seatOffset, std::remainder(yaw - att->vehicleTickYaw, 360.0f));
        pos                = EntityRenderPosition{pos.x + rotated.x, pos.y + rotated.y, pos.z + rotated.z};
        if (i > 1) {
            auto const nextHistory = poses.find(chain[i - 2]->vehicleKey);
            if (nextHistory == poses.end()) return std::nullopt;
            yaw = samplePose(nextHistory->second, sample).yaw;
        }
    }
    return pos;
}

} // namespace

struct EntityPoseHistory::State {
    Snapshot<PoseMap const>                                                              poses;
    Snapshot<WalkMap const>                                                              walks;
    Snapshot<AttachmentMap const>                                                        attachments;
    Snapshot<Interval<CameraOffsetSample> const>                                         camera;
    Snapshot<LocalViewInterval const>                                                    localView;
    std::mutex                                                                           pendingMutex;
    std::unordered_map<EntityRenderKey, Interval<EntityRenderPose>, EntityRenderKeyHash> pending;
    std::unordered_map<EntityRenderKey, Interval<WalkSample>, EntityRenderKeyHash>       pendingWalks;
    std::optional<Interval<CameraOffsetSample>>                                          pendingCamera;
    std::optional<LocalViewInterval>                                                     pendingLocalView;

    void
    publishAttachments(std::vector<std::pair<EntityRenderKey, std::optional<ReplayRidingAttachment>>> const& updates) {
        if (updates.empty()) return;
        auto const current = attachments.load();
        bool       changed = false;
        for (auto const& [key, attachment] : updates) {
            if (!attachment) changed = current && current->contains(key);
            else if (!current) changed = true;
            else {
                auto const it = current->find(key);
                changed       = it == current->end() || !sameAttachment(it->second, *attachment);
            }
            if (changed) break;
        }
        if (!changed) return;

        std::scoped_lock lock(pendingMutex);
        publishCopy(attachments, [&](AttachmentMap& next) {
            for (auto const& [key, attachment] : updates) {
                if (attachment && finite(*attachment)) next.insert_or_assign(key, *attachment);
                else next.erase(key);
            }
        });
    }
};

float interpolatePostureOffsetY(PlayerPosture previous, PlayerPosture current, float amount) noexcept {
    auto const offset = [](PlayerPosture posture) {
        if (posture.swimming || posture.crawling || posture.gliding) return -1.22f;
        return posture.sneaking ? -0.35f : 0.0f;
    };
    return std::lerp(offset(previous), offset(current), std::isfinite(amount) ? std::clamp(amount, 0.0f, 1.0f) : 0.0f);
}

std::optional<keyframe::CameraRenderState>
FollowHeldPose::update(int64_t tick, std::optional<keyframe::CameraRenderState> pose, bool seeking) noexcept {
    constexpr int graceTicks = 20;
    if (seeking) return mPose;
    if (pose && std::isfinite(pose->x) && std::isfinite(pose->y) && std::isfinite(pose->z)
        && std::isfinite(pose->yaw) && std::isfinite(pose->pitch) && std::isfinite(pose->roll)
        && std::isfinite(pose->fov)) {
        mPose         = pose;
        mLastTick     = tick;
        mMissingTicks = 0;
    } else if (mPose && tick != mLastTick) {
        // Only distinct played ticks count, regardless of render rate or seek distance.
        mLastTick = tick;
        if (++mMissingTicks >= graceTicks) clear();
    }
    return mPose;
}

float interpolateAngle(float previous, float current, float amount) noexcept {
    return previous + std::remainder(current - previous, 360.0f) * amount;
}

EntityRenderPosition rotateHorizontalOffset(EntityRenderPosition const& offset, float deltaYawDegrees) noexcept {
    if (!std::isfinite(deltaYawDegrees) || std::abs(deltaYawDegrees) < 1e-5f) return offset;
    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
    float const     rad       = deltaYawDegrees * kDegToRad;
    float const     cosine    = std::cos(rad);
    float const     sine      = std::sin(rad);
    return {offset.x * cosine - offset.z * sine, offset.y, offset.x * sine + offset.z * cosine};
}

EntityPoseHistory::EntityPoseHistory() : mState(std::make_unique<State>()) {}
EntityPoseHistory::~EntityPoseHistory()                                       = default;
EntityPoseHistory::EntityPoseHistory(EntityPoseHistory&&) noexcept            = default;
EntityPoseHistory& EntityPoseHistory::operator=(EntityPoseHistory&&) noexcept = default;

void EntityPoseHistory::queuePose(EntityRenderKey key, EntityRenderPose previous, EntityRenderPose current) {
    if (!finite(previous) || !finite(current)) return;
    std::scoped_lock lock(mState->pendingMutex);
    auto [entry, inserted] = mState->pending.try_emplace(key, Interval<EntityRenderPose>{0, 0, previous, current});
    if (!inserted) entry->second.current = current;
}

void EntityPoseHistory::queueWalkAnimation(
    EntityRenderKey key,
    float           previousSpeed,
    float           currentSpeed,
    float           previousPos,
    float           currentPos
) {
    if (!std::isfinite(previousSpeed) || !std::isfinite(currentSpeed) || !std::isfinite(previousPos)
        || !std::isfinite(currentPos)) {
        return;
    }
    std::scoped_lock lock(mState->pendingMutex);
    auto [entry, inserted] = mState->pendingWalks.try_emplace(
        key,
        Interval<WalkSample>{
            0,
            0,
            {previousSpeed, previousPos},
            {currentSpeed,  currentPos }
    }
    );
    if (!inserted) entry->second.current = {currentSpeed, currentPos};
}

void EntityPoseHistory::removeWalkAnimation(EntityRenderKey key) {
    std::scoped_lock lock(mState->pendingMutex);
    mState->pendingWalks.erase(key);
    if (auto const current = mState->walks.load(); current && current->contains(key)) {
        publishCopy(mState->walks, [&](WalkMap& next) { next.erase(key); });
    }
}

void EntityPoseHistory::noteRidingAttachment(
    EntityRenderKey                       passengerKey,
    std::optional<ReplayRidingAttachment> attachment
) {
    if (attachment && !finite(*attachment)) attachment.reset();
    mState->publishAttachments({
        {passengerKey, std::move(attachment)}
    });
}

void EntityPoseHistory::publishRidingAttachments(
    std::vector<std::pair<EntityRenderKey, std::optional<ReplayRidingAttachment>>> const& updates
) {
    if (updates.empty()) return;
    std::vector<std::pair<EntityRenderKey, std::optional<ReplayRidingAttachment>>> validated;
    validated.reserve(updates.size());
    for (auto const& [key, attachment] : updates) {
        if (attachment && !finite(*attachment)) {
            validated.emplace_back(key, std::nullopt);
        } else {
            validated.emplace_back(key, attachment);
        }
    }
    mState->publishAttachments(validated);
}

void EntityPoseHistory::refreshRidingAttachments(
    std::vector<EntityRenderKey> const& passengers,
    RidingAttachmentLookup const&       lookup
) {
    if (passengers.empty() || !lookup) return;
    std::vector<std::pair<EntityRenderKey, std::optional<ReplayRidingAttachment>>> updates;
    updates.reserve(passengers.size());
    for (auto const& key : passengers) updates.emplace_back(key, lookup(key));
    mState->publishAttachments(updates);
}

void EntityPoseHistory::queueCameraOffset(
    EntityRenderPosition            offset,
    float                           fov,
    std::optional<EntityRenderPose> view
) {
    if (!finite(offset)) return;
    if (view && !finite(*view)) view.reset();
    CameraOffsetSample const sample{
        offset,
        std::isfinite(fov) && fov > 1.0f && fov < 179.0f ? fov : 0.0f,
        std::move(view),
        {},
        0.0f,
    };
    std::scoped_lock lock(mState->pendingMutex);
    if (mState->pendingCamera) mState->pendingCamera->current = sample;
    else mState->pendingCamera = Interval<CameraOffsetSample>{0, 0, sample, sample};
    mState->pendingCamera->current.viewWeight = mState->pendingCamera->current.view ? 1.0f : 0.0f;
}

void EntityPoseHistory::queueLocalViewSamples(EntityRenderKey key, std::vector<LocalViewSample> samples) {
    std::erase_if(samples, [](LocalViewSample const& value) {
        return !(value.fraction > 0.0f && value.fraction < 1.0f) || !std::isfinite(value.pitch)
            || !std::isfinite(value.yaw);
    });
    std::ranges::stable_sort(samples, {}, &LocalViewSample::fraction);
    auto const duplicates = std::ranges::unique(samples, {}, &LocalViewSample::fraction);
    samples.erase(duplicates.begin(), duplicates.end());
    std::scoped_lock lock(mState->pendingMutex);
    if (samples.empty()) mState->pendingLocalView.reset();
    else mState->pendingLocalView = LocalViewInterval{key, 0, std::move(samples)};
}

void EntityPoseHistory::commit(int64_t tick) {
    if (tick < 0) return;
    std::scoped_lock lock(mState->pendingMutex);
    if (mState->pendingCamera) {
        auto const existing = mState->camera.load();
        auto const previous = existing ? existing->current : mState->pendingCamera->previous;
        mState->pendingCamera->current.sleepTicks =
            mState->pendingCamera->current.view ? previous.sleepTicks + 1.0f : 0.0f;
        mState->camera.store(
            std::shared_ptr<Interval<CameraOffsetSample> const>(
                std::make_shared<Interval<CameraOffsetSample> const>(Interval<CameraOffsetSample>{
                    std::max<int64_t>(0, tick - 1),
                    tick,
                    previous,
                    mState->pendingCamera->current,
                })
            )
        );
        mState->pendingCamera.reset();
    }
    // Each tick replaces the frames; a tick without them interpolates in a straight line.
    if (mState->pendingLocalView) {
        mState->pendingLocalView->tick = tick;
        mState->localView.store(
            std::shared_ptr<LocalViewInterval const>(
                std::make_shared<LocalViewInterval const>(std::move(*mState->pendingLocalView))
            )
        );
        mState->pendingLocalView.reset();
    } else if (mState->localView.load()) {
        mState->localView.store(std::shared_ptr<LocalViewInterval const>{});
    }
    if (!mState->pendingWalks.empty()) {
        publishCopy(mState->walks, [&](WalkMap& next) {
            next.reserve(next.size() + mState->pendingWalks.size());
            for (auto const& [key, pending] : mState->pendingWalks) {
                next.insert_or_assign(
                    key,
                    Interval<WalkSample>{std::max<int64_t>(0, tick - 1), tick, pending.previous, pending.current}
                );
            }
        });
        mState->pendingWalks.clear();
    }
    if (mState->pending.empty()) return;
    publishCopy(mState->poses, [&](PoseMap& next) {
        next.reserve(next.size() + mState->pending.size());
        for (auto const& [key, pending] : mState->pending) {
            auto const existing = next.find(key);
            auto const previous = existing == next.end() ? pending.previous : existing->second.current;
            next.insert_or_assign(
                key,
                Interval<EntityRenderPose>{std::max<int64_t>(0, tick - 1), tick, previous, pending.current}
            );
        }
    });
    mState->pending.clear();
}

void EntityPoseHistory::remove(EntityRenderKey key) {
    std::scoped_lock lock(mState->pendingMutex);
    mState->pending.erase(key);
    mState->pendingWalks.erase(key);
    if (auto const walks = mState->walks.load(); walks && walks->contains(key)) {
        publishCopy(mState->walks, [&](WalkMap& next) { next.erase(key); });
    }
    if (mState->pendingLocalView && mState->pendingLocalView->key == key) mState->pendingLocalView.reset();
    if (auto const view = mState->localView.load(); view && view->key == key) {
        mState->localView.store(std::shared_ptr<LocalViewInterval const>{});
    }
    if (auto const attachments = mState->attachments.load()) {
        bool const hasKey = attachments->contains(key) || std::ranges::any_of(*attachments, [&](auto const& entry) {
                                return entry.second.vehicleKey == key;
                            });
        if (hasKey) {
            publishCopy(mState->attachments, [&](AttachmentMap& next) {
                std::erase_if(next, [&](auto const& entry) {
                    return entry.first == key || entry.second.vehicleKey == key;
                });
            });
        }
    }
    if (auto const current = mState->poses.load(); current && current->contains(key)) {
        publishCopy(mState->poses, [&](PoseMap& next) { next.erase(key); });
    }
}

void EntityPoseHistory::clear() {
    std::scoped_lock lock(mState->pendingMutex);
    mState->pending.clear();
    mState->pendingWalks.clear();
    mState->pendingCamera.reset();
    mState->camera.store(std::shared_ptr<Interval<CameraOffsetSample> const>{});
    mState->pendingLocalView.reset();
    mState->localView.store(std::shared_ptr<LocalViewInterval const>{});
    mState->attachments.store(std::shared_ptr<AttachmentMap const>{});
    mState->walks.store(std::shared_ptr<WalkMap const>{});
    mState->poses.store(std::shared_ptr<PoseMap const>{});
}

bool EntityPoseHistory::hasCommittedPoses() const noexcept {
    if (!mState) return false;
    auto const poses = mState->poses.load();
    return poses && !poses->empty();
}

std::optional<EntityRenderPose>
EntityPoseHistory::sampleCommittedPose(EntityRenderKey key, ReplaySampleTime const& time) const {
    auto const poses = mState->poses.load();
    if (!poses) return std::nullopt;
    auto const entry = poses->find(key);
    if (entry == poses->end()) return std::nullopt;
    auto sampled = samplePose(entry->second, time);
    applyLocalView(sampled, mState->localView.load().get(), key, entry->second, time);
    return sampled;
}

std::optional<EntityRenderPose> EntityPoseHistory::sample(
    EntityRenderKey         key,
    ReplaySampleTime const& time,
    bool                    isRecorder,
    bool                    isPlayer,
    float                   eyeHeight,
    float                   postureOffsetY
) const {
    std::optional<EntityRenderPose> found;
    auto const                      poses = mState->poses.load();
    if (poses) {
        if (auto const entry = poses->find(key); entry != poses->end()) {
            found = samplePose(entry->second, time);
            applyLocalView(*found, mState->localView.load().get(), key, entry->second, time);
        }
    }
    if (!found) {
        // The seeded pose stays pending until the first tick commits it.
        std::scoped_lock lock(mState->pendingMutex);
        if (auto const pending = mState->pending.find(key); pending != mState->pending.end())
            found = pending->second.current;
    }
    if (!found) return std::nullopt;

    auto pose              = *found;
    bool attachedToVehicle = false;
    if (poses) {
        if (auto const attachments = mState->attachments.load()) {
            if (auto const attachedPos = resolveRidingPosition(key, *poses, *attachments, time)) {
                pose.position     = *attachedPos;
                attachedToVehicle = true;
            }
        }
    }
    // Any other entity records its feet and turns its head independently of its body.
    if (!isPlayer) {
        pose.position.y += std::isfinite(eyeHeight) ? std::max(0.0f, eyeHeight) : 0.0f;
        pose.yaw         = pose.headYaw;
        return pose;
    }
    // Recorded player positions are already standing eye height. Another player has no camera track.
    if (!isRecorder) {
        if (!attachedToVehicle && std::isfinite(postureOffsetY)) pose.position.y += postureOffsetY;
        return pose;
    }
    if (auto const camera = sampleCameraOffset(time)) {
        if (!attachedToVehicle) {
            pose.position.x += camera->offset.x;
            pose.position.y += camera->offset.y;
            pose.position.z += camera->offset.z;
        }
        if (camera->view && camera->viewWeight > 0.0f) {
            float const w       = std::clamp(camera->viewWeight, 0.0f, 1.0f);
            auto const  blended = blendPose(pose, *camera->view, w);
            pose.position       = lerpPos(pose.position, camera->view->position, w);
            pose.pitch          = blended.pitch;
            pose.yaw            = blended.yaw;
        }
    }
    return pose;
}

std::optional<EntityWalkAnimationSample>
EntityPoseHistory::sampleWalkAnimation(EntityRenderKey key, ReplaySampleTime const& time) const {
    if (auto const walks = mState->walks.load()) {
        if (auto const entry = walks->find(key); entry != walks->end()) return sampleWalk(entry->second, time);
    }
    std::scoped_lock lock(mState->pendingMutex);
    if (auto const pending = mState->pendingWalks.find(key); pending != mState->pendingWalks.end()) {
        return pending->second.current;
    }
    return std::nullopt;
}

std::optional<CameraOffsetSample> EntityPoseHistory::sampleCameraOffset(ReplaySampleTime const& time) const {
    if (auto const history = mState->camera.load()) return blendCameraOffset(*history, time);
    // The snapshot's sample stays pending until the first tick commits it.
    std::scoped_lock lock(mState->pendingMutex);
    if (mState->pendingCamera) return mState->pendingCamera->current;
    return std::nullopt;
}

std::optional<keyframe::CameraRenderState>
EntityPoseHistory::sampleCamera(EntityRenderKey key, ReplaySampleTime const& time) const {
    auto const pose = sample(key, time, true, true, 0.0f, 0.0f);
    if (!pose) return std::nullopt;
    auto const camera = sampleCameraOffset(time);
    return keyframe::CameraRenderState{
        pose->position.x,
        pose->position.y,
        pose->position.z,
        pose->yaw,
        pose->pitch,
        0.0f,
        camera && camera->fov > 0.0f ? camera->fov : 70.0f,
    };
}

} // namespace playback::core::replay

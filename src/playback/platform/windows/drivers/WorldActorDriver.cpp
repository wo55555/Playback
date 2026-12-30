#include "WorldInternal.h"
#include "playback/game/caps/ActorAccessCap.h"
#include "mc/network/packet/AddPlayerPacket.h"
#include "mc/world/actor/player/LayeredAbilities.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/recording/RecordingTypes.h"
#include "playback/core/replay/ActorPoseWritePlan.h"
#include "playback/core/replay/ReplayActorAnimPolicy.h"
#include "playback/core/replay/ReplayAnimTickCoordinator.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/platform/windows/game/compat/EntityCompat.h"
#include "playback/platform/windows/visuals/ReplayEntityInterpolator.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/ItemData.h"
#include "mc/network/packet/ItemRegistryPacket.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/storage/LevelData.h"
#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>
#include "mc/world/actor/player/Player.h"
#include <stdexcept>
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/shared_types/legacy/actor/ArmorSlot.h"
#include "mc/entity/components/ActorHeadRotationComponent.h"
#include "mc/entity/components/MobBodyRotationComponent.h"
#include "mc/entity/components/MovementInterpolatorComponent.h"
#include "mc/network/packet/AddActorPacket.h"
#include "mc/network/packet/AddItemActorPacket.h"
#include "mc/network/packet/InventorySlotPacket.h"
#define PLAYBACK_WINDOWS_WORLD_ACTOR
#include "playback/platform/windows/abi/WorldAbiCompat.h"
#undef PLAYBACK_WINDOWS_WORLD_ACTOR
#include "mc/deps/core/math/Vec2.h"
#include "mc/legacy/ActorRuntimeID.h"
#include "mc/world/ContainerID.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/player/Inventory.h"
#include "mc/world/attribute/Attribute.h"
#include "mc/world/attribute/AttributeData.h"
#include "mc/world/attribute/AttributeInstance.h"
#include "mc/world/attribute/AttributeInstanceConstRef.h"
#include "mc/world/attribute/AttributeInstanceHandle.h"
#include "mc/world/attribute/AttributeModifier.h"
#include "mc/world/attribute/BaseAttributeMap.h"
#include "mc/world/attribute/SharedAttributes.h"
#include "mc/world/item/ItemStack.h"
#include "mc/world/item/NetworkItemStackDescriptor.h"
#include <bit>
#include "mc/deps/ecs/gamerefs_entity/EntityContext.h"
#include "mc/deps/ecs/strict/StrictEntityContext.h"
#include "mc/deps/vanilla_components/OffsetsComponent.h"
#include "mc/deps/vanilla_components/OnGroundFlagComponent.h"
#include "mc/deps/vanilla_components/PlayerIsSleepingFlagComponent.h"
#include "mc/deps/vanilla_components/StateVectorComponent.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/FallFlyTicksComponent.h"
#include "mc/entity/components/ItemInUseComponent.h"
#include "mc/entity/components/ItemInUseTicksDuringMovementComponent.h"
#include "mc/entity/components/MovementWasCorrectedComponent.h"
#include "mc/entity/components/RenderPositionComponent.h"
#include "mc/entity/components/RenderRotationComponent.h"
#include "mc/entity/components/WalkDistComponent.h"
#include "mc/platform/UUID.h"
#include "mc/world/actor/BuiltInActorComponents.h"

#if PLAYBACK_WINDOWS_HAS_MOB_EQUIPMENT_PAYLOAD
// These headers declare descriptor assignment without supplying its definition.
NetworkItemStackDescriptor& NetworkItemStackDescriptor::operator=(NetworkItemStackDescriptor const&) = default;
#endif

namespace playback::game::world {
using namespace native;
using namespace internal;

namespace internal {
ActorKey keyOf(Actor& a) { return {a.getOrCreateUniqueID().rawID, static_cast<uint64_t>(a.getRuntimeID().rawID)}; }
} // namespace internal

namespace {
using core::replay::ReplayHudPath;
using core::replay::ReplayHudStage;
using game::compat::dimensionIdValue;

// Keep the hotbar packet alive through the remaining snapshot and group equipment per actor.
constexpr auto kHudOrder = core::replay::replayHudOrder(ReplayHudPath::LiveOnly);

struct LiveActorTransform {
    ::Vec3 position;
    ::Vec2 rotation;
    float  headYaw, bodyYaw;
};
LiveActorTransform readLiveActorTransform(Actor const& actor) {
    auto        position     = actor.getPosition();
    auto        rotation     = actor.getRotation();
    auto const& context      = actor.getEntityContext();
    auto const  interpolator = context.tryGetComponent<MovementInterpolatorComponent>();
    // The interpolation target can lead passengers by three ticks. Keep vehicle and rider together.
    auto const plan = core::replay::planReplayCaptureInterp(
        interpolator != nullptr,
        interpolator && actor.hasPassenger(),
        interpolator ? interpolator->mPositionSteps : 0,
        interpolator ? interpolator->mRotationSteps : 0,
        interpolator ? interpolator->mHeadYawSteps : 0
    );
    if (plan.position) position = *interpolator->mPos;
    if (plan.rotation) rotation = *interpolator->mRot;
    float headYaw = rotation.y;
    if (auto const head = context.tryGetComponent<ActorHeadRotationComponent>()) headYaw = head->mYHeadRot;
    if (plan.headYaw) headYaw = interpolator->mHeadYaw;
    float bodyYaw = rotation.y;
    if (auto const body = context.tryGetComponent<MobBodyRotationComponent>()) bodyYaw = body->mYBodyRot;
    return {position, rotation, headYaw, bodyYaw};
}

void syncAddActorPacketTransform(::Packet& packet, Actor const& actor) {
    // Client spawn data is stale by the time a later snapshot is taken.
    switch (packet.getId()) {
    case MinecraftPacketIds::AddItemActor: {
        auto& addItem     = static_cast<AddItemActorPacket&>(packet);
        addItem.mPos      = readLiveActorTransform(actor).position;
        addItem.mVelocity = actor.getPosDelta();
        break;
    }
    case MinecraftPacketIds::AddActor: {
        auto const transform    = readLiveActorTransform(actor);
        auto&      addActor     = static_cast<AddActorPacket&>(packet);
        addActor.mPos           = transform.position;
        addActor.mRot           = transform.rotation;
        addActor.mYHeadRotation = transform.headYaw;
        addActor.mYBodyRotation = transform.bodyYaw;
        break;
    }
    default:
        break;
    }
}

std::shared_ptr<::Packet> makeHudSlotPacket(ContainerID container, int slot, ItemStack const& item) {
#if PLAYBACK_WINDOWS_HAS_INVENTORY_SLOT_PAYLOAD
    return std::make_shared<InventorySlotPacket>(InventorySlotPacketPayload(container, slot, item));
#else
    return std::make_shared<InventorySlotPacket>(container, static_cast<uint>(slot), item);
#endif
}

std::shared_ptr<::Packet> makeHudAttributePacket(Player& player, ActorRuntimeID runtimeId) {
    auto const attributes = {
        &SharedAttributes::HEALTH(),
        &SharedAttributes::ABSORPTION(),
        &Player::HUNGER(),
        &Player::SATURATION(),
        &Player::LEVEL(),
        &Player::EXPERIENCE(),
    };
    std::vector<AttributeInstanceHandle> handles;
    handles.reserve(attributes.size());
    for (auto const* attribute : attributes) {
        auto const instance = player.getAttribute(*attribute);
        if (!instance.mPtr) continue;
        AttributeInstanceHandle handle;
        handle.mAttributeID = attribute->mIDValue;
        handles.push_back(handle);
    }
    auto const zeroTick = []() noexcept { return std::bit_cast<PlayerInputTick>(uint64_t{0}); };
#if PLAYBACK_WINDOWS_HAS_UPDATE_ATTRIBUTES_PAYLOAD
    // Construct the payload in place: AttributeModifier has no exported copy constructor.
    return std::shared_ptr<UpdateAttributesPacket>(new UpdateAttributesPacket(
        UpdateAttributesPacketPayload(runtimeId, *player.getAttributes(), handles, zeroTick())
    ));
#else
    return std::make_shared<UpdateAttributesPacket>(runtimeId, *player.getAttributes(), handles, zeroTick());
#endif
}
void pinMotion(
    Actor&        actor,
    ::Vec3 const& pos,
    ::Vec3 const& prev,
    Vec2 const&   rot,
    float         head,
    float         body,
    bool          riding
) {
    auto& context = actor.getEntityContext();
    // Snapping all rotations requires no reads from the previous components.
    core::replay::ActorPoseSnapshot const prevSnap{};
    auto const plan = core::replay::makeTickMovePlan(
        !riding, {pos.x, pos.y, pos.z}, {prev.x, prev.y, prev.z}, {rot.x, rot.y}, head, body, prevSnap,
        core::replay::RotationPrevPolicy::SnapToCurrent
    );
    auto const position = [](core::replay::EntityRenderPosition p) { return ::Vec3{p.x, p.y, p.z}; };
    Vec2 const rotationValue{plan.rot.pitch, plan.rot.yaw};
    actor.setYHeadRotations(plan.head, plan.headO);
    if (auto yaw = context.tryGetComponent<MobBodyRotationComponent>()) {
        yaw->mYBodyRot  = plan.body;
        yaw->mYBodyRotO = plan.bodyO;
    }
    actor.mBuiltInComponents->mActorRotationComponent->mRot = rotationValue;
    actor.mBuiltInComponents->mActorRotationComponent->mRotPrev = Vec2{plan.rotPrev.pitch, plan.rotPrev.yaw};
    if (auto rotation = context.tryGetComponent<RenderRotationComponent>()) rotation->mRot = rotationValue;
    // The vehicle owns the passenger's position, including the seat offset.
    if (plan.writePos) {
        auto& state     = *actor.mBuiltInComponents->mStateVectorComponent;
        state.mPos      = position(plan.pos);
        state.mPosPrev  = position(plan.posPrev);
        state.mPosDelta = position(plan.posDelta);
        if (auto render = context.tryGetComponent<RenderPositionComponent>()) render->mValue = position(plan.pos);
    }
    if (plan.syncAabb) visuals::syncReplayEntityBoundingBox(actor, {plan.pos.x, plan.pos.y, plan.pos.z});
    if (auto interp = context.tryGetComponent<MovementInterpolatorComponent>()) {
        auto const& write = plan.interp;
        if (write.writePos) *interp->mPos = position(write.pos);
        if (write.clearPosSteps) interp->mPositionSteps = 0;
        *interp->mRot    = Vec2{write.rot.pitch, write.rot.yaw};
        interp->mHeadYaw = write.headYaw;
        if (write.clearRotAndHeadSteps) {
            interp->mRotationSteps = 0;
            interp->mHeadYawSteps  = 0;
        }
    }
}

Packet mainHandPacket(Actor& actor, int slot) {
    return encode(MobEquipmentPacket(actor.getRuntimeID(), actor.getCarriedItem(), slot, slot, ContainerID::Inventory));
}

void appendArmorEquipment(std::vector<Packet>& out, Actor& actor, ActorRuntimeID runtime) {
    using Slot = SharedTypes::Legacy::EquipmentSlot;
    auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::MobArmorEquipment);
    if (!packet) throw std::runtime_error("Unable to create snapshot armor packet");
    auto& armor = static_cast<MobArmorEquipmentPacket&>(*packet);
    armor.mRuntimeId = runtime;
    armor.mHead  = NetworkItemStackDescriptor(actor.getEquippedSlot(Slot::Head));
    armor.mTorso = NetworkItemStackDescriptor(actor.getEquippedSlot(Slot::Torso));
    armor.mLegs  = NetworkItemStackDescriptor(actor.getEquippedSlot(Slot::Legs));
    armor.mFeet  = NetworkItemStackDescriptor(actor.getEquippedSlot(Slot::Feet));
    armor.mBody  = NetworkItemStackDescriptor(actor.getEquippedSlot(Slot::Body));
    out.push_back(encode(armor));
}

void appendEquipmentStage(std::vector<Packet>& out, Actor& actor, ReplayHudStage stage) {
    auto const runtime = actor.getRuntimeID();
    switch (stage) {
    case ReplayHudStage::MainHand: {
        int const slot = actor.isPlayer() ? static_cast<Player&>(actor).getSelectedItemSlot() : 0;
        out.push_back(mainHandPacket(actor, slot));
        break;
    }
    case ReplayHudStage::OffhandEquipment:
        out.push_back(encode(MobEquipmentPacket(runtime, actor.getOffhandSlot(), 0, 0, ContainerID::Offhand)));
        break;
    case ReplayHudStage::ArmorEquipment:
        appendArmorEquipment(out, actor, runtime);
        break;
    default:
        break;
    }
}

void appendEquipment(std::vector<Packet>& out, Actor& actor) {
    if (!actor.isPlayer() && !actor.hasCategory(ActorCategory::Mob)) return;
    for (auto stage : kHudOrder) appendEquipmentStage(out, actor, stage);
}

Actor*   resolve(ActorKey k) {
    auto* p = local();
    auto* a = keyOf(*p) == k ? p : p->getLevel().fetchEntity(ActorUniqueID{k.uniqueId}, false);
    return a && a->getDimensionId() == p->getDimensionId() && keyOf(*a) == k ? a : nullptr;
}
} // namespace

namespace {
namespace actor {
Result<std::string> serializeItemRegistry(Context& c, WorldGuard g) try {
    WORLD_GUARD();
    auto p = MinecraftPackets::createPacket(MinecraftPacketIds::ItemRegistryPacket);
    if (!p || p->getId() != MinecraftPacketIds::ItemRegistryPacket) return unavailable(__func__);
    auto& items = *static_cast<ItemRegistryPacket&>(*p).mItems;
    items       = ItemData::fromItemRegistry(local()->getLevel().getItemRegistry());
    if (items.empty()) return failed(__func__);
    auto body = encode(*p).payload;
    if (!decode(p->getId(), body)) return failed(__func__);
    return body;
} catch (...) {
    return failed(__func__);
}
} // namespace actor
} // namespace
namespace {
struct ActorKeyHash {
    size_t operator()(ActorKey key) const noexcept {
        return static_cast<uint64_t>(key.uniqueId) ^ std::rotl(key.runtimeId, 32);
    }
};

void visitWorldActors(LocalPlayer& p, auto&& visit) {
    auto add = [&](Actor* a) {
        if (a && a->getDimensionId() == p.getDimensionId()) visit(*a, keyOf(*a));
    };
    add(&p);
    for (auto* a : p.getLevel().getRuntimeActorList()) add(a);
    p.getLevel().forEachPlayer([&](Player& player) {
        add(&player);
        return true;
    });
}

ActorState buildActorState(Actor& a, ActorKey k, WorldGuard g, ActorDetail detail, bool readMetadata = true) {
    auto       t = readLiveActorTransform(a);
    ActorState s{
        k.uniqueId,
        k.runtimeId,
        g.dimensionId,
        readMetadata ? a.getTypeName() : std::string{},
        readMetadata ? a.getNameTag() : std::string{},
        {t.position.x, t.position.y, t.position.z},
        t.rotation.y,
        t.rotation.x,
        t.headYaw,
        a.isPlayer(),
        a.isOnGround(),
        t.bodyYaw,
        a.isAlive(),
        {}
    };
    if (detail == ActorDetail::WithSpawn) {
        auto spawn = a.tryCreateAddActorPacket();
        bool const isPlayer = a.isPlayer();
        if (isPlayer) {
            auto& player = static_cast<Player&>(a);
            bool const hasAddPlayer = spawn && spawn->getId() == MinecraftPacketIds::AddPlayer;
            if (core::replay::shouldSynthesizeReplayPlayer(isPlayer, hasAddPlayer))
                spawn = std::make_unique<AddPlayerPacket>(player);
            auto& addPlayer = static_cast<AddPlayerPacket&>(*spawn);
            auto& level = player.getLevel();
            addPlayer.mPlayerGameType = static_cast<GameType>(core::protocol::resolvePlayerGameType(
                static_cast<int32_t>(player.getPlayerGameType()), static_cast<int32_t>(level.getDefaultGameType())
            ));
        }
        if (spawn) {
            syncAddActorPacketTransform(*spawn, a);
            s.spawnPacket = encode(*spawn);
        }
    }
    return s;
}
} // namespace
namespace {
namespace actor {
Result<std::vector<ActorKey>> enumerateActors(Context& c, WorldGuard g) {
    WORLD_GUARD();
    std::vector<ActorKey>       out;
    std::unordered_set<int64_t> seen;
    visitWorldActors(*local(), [&](Actor&, ActorKey k) {
        if (seen.insert(k.uniqueId).second) out.push_back(k);
    });
    return out;
}
Result<ActorCaptureBatch> captureActorStates(Context& c, WorldGuard g, ActorCaptureOptions const& options) try {
    WORLD_GUARD();
    ActorCaptureBatch out;
    auto*             p       = local();
    auto const        exclude = options.excludeActor;
    std::unordered_set<ActorKey, ActorKeyHash> known(options.knownActors.begin(), options.knownActors.end());
    std::unordered_set<int64_t>  seenUniqueIds;
    std::unordered_set<uint64_t> seenRuntimeIds;
    seenUniqueIds.reserve(known.size());
    seenRuntimeIds.reserve(known.size());
    out.actors.reserve(known.size());
    visitWorldActors(*p, [&](Actor& a, ActorKey k) {
        if (!k.uniqueId || !k.runtimeId || seenUniqueIds.contains(k.uniqueId) || seenRuntimeIds.contains(k.runtimeId))
            return;
        if (dimensionIdValue(a.getDimensionId()) != g.dimensionId || resolve(k) != &a) return;
        seenUniqueIds.insert(k.uniqueId);
        seenRuntimeIds.insert(k.runtimeId);
        bool const excluded = k.uniqueId == exclude.uniqueId || k.runtimeId == exclude.runtimeId;
        auto const plan = core::replay::planActorCapture(
            &a == p,
            excluded,
            known.contains(k),
            options.includeLocalActor,
            options.localDetail == ActorDetail::WithSpawn,
            options.unknownDetail == ActorDetail::WithSpawn
        );
        if (!plan.includeActor && !plan.captureLocal) return;
        auto const detail = plan.emitActorSpawn || plan.emitLocalSpawn ? ActorDetail::WithSpawn : ActorDetail::Pose;
        auto       state  = buildActorState(a, k, g, detail, plan.readMetadata);
        if (!plan.includeActor) {
            out.localActor = std::move(state);
            return;
        }
        if (plan.captureLocal) {
            out.localActor = state;
            if (plan.stripLocalSpawn) out.localActor->spawnPacket.reset();
            if (plan.stripActorSpawn) state.spawnPacket.reset();
        }
        out.actors.push_back(std::move(state));
    });
    if (out.localActor && p) {
        auto& snapshot = *out.localActor;
        snapshot.swinging = [](auto& player) -> bool {
            if constexpr (requires { player.mSwingingHand.get(); }) {
                return player.mSwingingHand.get().has_value();
            } else if constexpr (requires { player.mSwingingHand; }) {
                return player.mSwingingHand.has_value();
            } else {
                return player.mSwinging;
            }
        }(*p);
        snapshot.swingTime = p->mSwingTime;
    }
    if (out.localActor && options.previousLocalSlot) {
        int const slot = p->getSelectedItemSlot();
        if (core::recording::needsLocalMainHand(options.previousLocalSlot, slot))
            out.localMainHand = mainHandPacket(*p, slot);
    }
    return out;
} catch (...) {
    return failed(__func__);
}
Result<std::optional<ActorState>> readActorState(Context& c, WorldGuard g, ActorKey k, ActorDetail detail) try {
    WORLD_GUARD();
    auto* a = resolve(k);
    if (!a) return std::optional<ActorState>{};
    return std::optional{buildActorState(*a, k, g, detail)};
} catch (...) {
    return failed(__func__);
}
Result<std::optional<ActorState>> readLocalActor(Context& c, WorldGuard g, ActorDetail d) {
    WORLD_GUARD();
    return readActorState(c, g, keyOf(*local()), d);
}
Result<std::vector<Packet>> readInventoryAndHud(
    Context& c, WorldGuard g, ActorKey k, bool includeOtherEquipment = true
) try {
    WORLD_GUARD();
    auto* a = resolve(k);
    if (!a || !a->isPlayer()) return invalid(__func__);
    auto&               p = static_cast<Player&>(*a);
    int const           selected = p.getSelectedItemSlot();
    static_assert(core::replay::kHotbarSlotCount <= core::replay::kInventorySlotCount);
    if (!core::replay::isValidHotbarSlot(selected)) return invalid(__func__);
    std::vector<Packet> out;
    for (auto stage : kHudOrder) {
        switch (stage) {
        case ReplayHudStage::Inventory:
            for (int i = 0; i < core::replay::kInventorySlotCount; ++i)
                out.push_back(encode(*makeHudSlotPacket(ContainerID::Inventory, i, p.getInventory().getItem(i))));
            break;
        case ReplayHudStage::Armor:
            for (int i = 0; i < core::replay::kArmorSlotCount; ++i)
                out.push_back(encode(
                    *makeHudSlotPacket(ContainerID::Armor, i, p.getArmor(static_cast<SharedTypes::Legacy::ArmorSlot>(i)))
                ));
            break;
        case ReplayHudStage::Offhand:
            out.push_back(encode(*makeHudSlotPacket(ContainerID::Offhand, 0, p.getOffhandSlot())));
            break;
        case ReplayHudStage::Hotbar: {
            PlayerHotbarPacket bar;
            bar.mSelectedSlot     = selected;
            bar.mShouldSelectSlot = true;
            bar.mContainerId      = ContainerID::Inventory;
            out.push_back(encode(bar));
            break;
        }
        case ReplayHudStage::Attributes:
            out.push_back(encode(*makeHudAttributePacket(p, p.getRuntimeID())));
            break;
        case ReplayHudStage::MainHand:
        case ReplayHudStage::OffhandEquipment:
        case ReplayHudStage::ArmorEquipment:
            appendEquipmentStage(out, p, stage);
            break;
        case ReplayHudStage::OtherEquipment: {
            if (!includeOtherEquipment) break;
            bool const localSnapshot = &p == local();
            if (localSnapshot) {
                // The snapshot appends this batch after all spawns and remaps local references together.
                auto actors = enumerateActors(c, g);
                if (auto error = errorOf(actors)) return *error;
                for (auto const& key : std::get<0>(actors)) {
                    bool const sameUid = key.uniqueId == k.uniqueId;
                    if (sameUid) continue;
                    auto*      actor = resolve(key);
                    bool const alive = actor && actor->isAlive();
                    if (!alive) continue;
                    bool const player    = actor->isPlayer();
                    bool const mob       = !player && actor->hasCategory(ActorCategory::Mob);
                    bool const spawnable = mob && actor->tryCreateAddActorPacket();
                    if (core::replay::includeReplayOtherEquipment(localSnapshot, sameUid, alive, player, mob, spawnable))
                        appendEquipment(out, *actor);
                }
            }
            break;
        }
        default:
            break;
        }
    }
    return out;
} catch (...) {
    return failed(__func__);
}

struct AnimationTrack {
    visuals::EntityRenderKey       key;
    core::replay::ReplayTrackState state{};
};

constexpr float kSleepingHeightOffset        = 0.2f;
constexpr float kDefaultStandingHeightOffset = 1.62001f;

void syncGround(Actor& a, bool onGround) {
    auto& ctx = a.getEntityContext();
    if (onGround) {
        if (!ctx.hasComponent<OnGroundFlagComponent>()) ctx.getRegistry().emplace<OnGroundFlagComponent>(ctx.mEntity);
    } else {
        ctx.removeComponent<OnGroundFlagComponent>();
    }
}

void restoreSleepingState(Actor& a, float restoreOffset) {
    auto& ctx     = a.getEntityContext();
    bool  changed = false;
    if (auto* offsets = ctx.tryGetComponent<OffsetsComponent>().as_ptr()) {
        float const current = static_cast<float>(offsets->mHeightOffset);
        if (!std::isfinite(current) || std::abs(current - restoreOffset) > 1e-3f) {
            offsets->mHeightOffset = restoreOffset;
            changed                = true;
        }
    }
    if (ctx.hasComponent<PlayerIsSleepingFlagComponent>()) {
        ctx.removeComponent<PlayerIsSleepingFlagComponent>();
        changed = true;
    }
    if (changed) {
        auto const pos = a.getPosition();
        visuals::syncReplayEntityBoundingBox(a, {pos.x, pos.y, pos.z});
    }
}

void syncSleeping(Actor& a, int64_t id, std::unordered_map<int64_t, float>& savedStandingHeightOffsets) {
    if (!a.isPlayer()) return;
    auto&      ctx      = a.getEntityContext();
    bool const sleeping = a.getStatusFlag(ActorFlags::Sleeping);
    bool const hasTag   = ctx.hasComponent<PlayerIsSleepingFlagComponent>();
    auto*      offsets  = ctx.tryGetComponent<OffsetsComponent>().as_ptr();
    bool       changed  = false;
    if (sleeping) {
        if (offsets) {
            float const current = static_cast<float>(offsets->mHeightOffset);
            auto [it, inserted] = savedStandingHeightOffsets.try_emplace(id, kDefaultStandingHeightOffset);
            if (inserted && std::isfinite(current) && std::abs(current - kSleepingHeightOffset) > 1e-3f) {
                it->second = current;
            }
            if (!std::isfinite(current) || std::abs(current - kSleepingHeightOffset) > 1e-3f) {
                offsets->mHeightOffset = kSleepingHeightOffset;
                changed                = true;
            }
        }
        if (!hasTag) {
            ctx.getRegistry().emplace<PlayerIsSleepingFlagComponent>(ctx.mEntity);
            changed = true;
        }
        if (changed) {
            auto const pos = a.getPosition();
            visuals::syncReplayEntityBoundingBox(a, {pos.x, pos.y, pos.z});
        }
    } else {
        auto const  savedIt       = savedStandingHeightOffsets.find(id);
        bool const  hadSaved      = savedIt != savedStandingHeightOffsets.end();
        float const restoreOffset = hadSaved ? savedIt->second : kDefaultStandingHeightOffset;
        if (hadSaved) savedStandingHeightOffsets.erase(savedIt);
        if (hadSaved || hasTag) restoreSleepingState(a, restoreOffset);
    }
}

void stepGlide(Actor& a, bool snap) {
    auto& ctx = a.getEntityContext();
    bool const gliding = a.getStatusFlag(ActorFlags::Gliding);
    auto ticks = ctx.tryGetComponent<FallFlyTicksComponent>();
    if (!ticks && gliding) {
        ctx.getRegistry().emplace<FallFlyTicksComponent>(ctx.mEntity);
        ticks = ctx.tryGetComponent<FallFlyTicksComponent>();
    }
    if (ticks) ticks->mValue = core::replay::stepFallFlyTicks(ticks->mValue, gliding, snap);
}

void publishWalk(Actor& a, AnimationTrack const& track, core::replay::ReplayWalkUpdate const& update) {
    if (!update.publish) return;
    if (auto dist = a.getEntityContext().tryGetComponent<WalkDistComponent>()) {
        dist->mPrevious = dist->mCurrent;
        if (update.distance) dist->mCurrent += *update.distance;
    }
    auto const& state = track.state.walk;
    if (auto* walk = compat::walkAnimationComponent(a)) {
        walk->mWalkAnimSpeedO = state.speedOld;
        walk->mWalkAnimSpeed  = state.speedNew;
        walk->mWalkAnimPos    = state.pos;
    }
    visuals::queueReplayEntityWalkAnimation(track.key, update.previousSpeed, state.speedNew, update.previousPos, state.pos);
}

std::optional<visuals::EntityRenderKey> renderKey(Actor& a) {
    auto strict = a.getLevel().fetchStrictEntity(a.getOrCreateUniqueID(), false);
    auto entity = *strict.mEntity;
    if (entity.isNull()) return std::nullopt;
    return visuals::EntityRenderKey{strict.mRegistryId, entity.mRawId};
}

struct ReplayAnimations {
    std::weak_ptr<core::replay::EntityRenderPoseStore const> source;
    WorldGuard                                               guard{};
    int                                                      committed{-1};
    std::unordered_map<int64_t, AnimationTrack>              tracks;
    std::unordered_map<int64_t, float>                       savedStandingHeightOffsets;
    core::replay::ItemUseTickTracker                         itemUse;

    void syncSleeping(Actor& a, int64_t id) { actor::syncSleeping(a, id, savedStandingHeightOffsets); }

    void restoreAndClearSleeping(Actor& a, int64_t id) {
        auto const it = savedStandingHeightOffsets.find(id);
        if (it == savedStandingHeightOffsets.end()) return;
        float const restoreOffset = it->second;
        savedStandingHeightOffsets.erase(it);
        restoreSleepingState(a, restoreOffset);
    }

    void restoreAllSleeping(Level& level, WorldGuard g) {
        for (auto const& [id, restoreOffset] : savedStandingHeightOffsets) {
            auto* a = level.fetchEntity(ActorUniqueID{id}, false);
            if (a && a != local() && a->isPlayer() && dimensionIdValue(a->getDimensionId()) == g.dimensionId) {
                restoreSleepingState(*a, restoreOffset);
            }
        }
    }

    void clear() {
        for (auto const& [id, track] : tracks) visuals::removeReplayEntityWalkAnimation(track.key);
        tracks.clear();
        savedStandingHeightOffsets.clear();
        itemUse.beginTick(false);
        committed = -1;
    }

    static std::optional<int64_t> subjectActorIdForGuard(Context const& c, WorldGuard g) {
        if (!c.baseline || c.baseline->guard != g) return std::nullopt;
        auto const presentation = c.presentation.load();
        return presentation ? presentation->observer.subjectActorId : std::nullopt;
    }

    void syncItemUse(Actor& a, int64_t id, bool hold) {
        auto&       ctx  = a.getEntityContext();
        auto        use  = ctx.tryGetComponent<ItemInUseComponent>();
        auto const* item = use ? use->mItem.get().get() : nullptr;
        if (!use || !item || use->mDuration <= 0) {
            itemUse.endUse(id);
            return;
        }
        use->mDuration = hold
            ? itemUse.holdBaseline(id, true, item, use->mDuration)
            : itemUse.step(
                  id, true, item, use->mDuration, ctx.hasComponent<ItemInUseTicksDuringMovementComponent>()
              );
    }

    // A late observation of a pose commit can invalidate stale baselines, but must never
    // decrement an item that may have started during the intervening native tick.
    core::replay::ReplayAnimTickResult sync(
        Context& c, WorldGuard g, std::optional<bool> bulkCatchUp = {}, bool hold = false
    ) {
        core::replay::EntityPoseSampler sampler;
        {
            std::lock_guard lock(c.mutex);
            sampler = c.entityPoseSampler;
        }
        int const  tick       = sampler.store ? static_cast<int>(sampler.store->lastCommittedTick()) : -1;
        auto const subjectId  = subjectActorIdForGuard(c, g);
        bool const hasSubject = visuals::hasReplaySubject();
        bool const player     = hasSubject && visuals::isReplaySubjectPlayer();
        bool const recorder   = player && visuals::isReplaySubjectRecorder();
        auto&      level      = local()->getLevel();
        visuals::ReplaySubjectPosture posture{};

        struct Adapter {
            ReplayAnimations&                                                 self;
            WorldGuard                                                        g;
            std::shared_ptr<core::replay::EntityRenderPoseStore const> const& store;
            Level&                                                            level;
            bool                                                              hasSubject;
            visuals::ReplaySubjectPosture&                                    posture;

            void onReset() {
                if (self.guard == g) self.restoreAllSleeping(level, g);
                self.clear();
                self.source = store;
                self.guard  = g;
            }
            core::replay::ReplayTrackResolution<Actor*> resolveTrack(int64_t id, AnimationTrack const& track) {
                auto*      a        = level.fetchEntity(ActorUniqueID{id}, false);
                bool const resolved = a && a != local() && dimensionIdValue(a->getDimensionId()) == g.dimensionId;
                bool const sameId   = resolved && renderKey(*a) == track.key;
                bool const isPlayer = resolved && a->isPlayer();
                bool const isSubj   = isPlayer && hasSubject && visuals::isReplaySubject(track.key);
                return {resolved ? a : nullptr, sameId, isPlayer, isSubj};
            }
            void removeWalk(int64_t id, AnimationTrack const& track) {
                visuals::removeReplayEntityWalkAnimation(track.key);
                self.savedStandingHeightOffsets.erase(id);
            }
            void onBeginTickTrack(
                int64_t                                id,
                AnimationTrack const&                  track,
                Actor*                                 a,
                core::replay::ReplayTrackFinish const& finish,
                bool                                   snap
            ) {
                syncGround(*a, track.state.grounded);
                if (a->isPlayer()) self.syncSleeping(*a, id);
                publishWalk(*a, track, finish.walk);
                // Sleeping and sneaking can change on ticks without a movement sample.
                if (finish.capturePosture) {
                    posture.sneaking      = a->getStatusFlag(ActorFlags::Sneaking);
                    posture.swimming      = a->getStatusFlag(ActorFlags::Swimming);
                    posture.crawling      = a->getStatusFlag(ActorFlags::Crawling);
                    posture.gliding       = a->getStatusFlag(ActorFlags::Gliding);
                    posture.sleeping      = a->getStatusFlag(ActorFlags::Sleeping);
                    posture.actorSleeping = a->isSleeping();
                }
                if (finish.stepGlide && track.state.recordedPlayer) stepGlide(*a, snap);
            }
            void onSyncItemUse(int64_t id, Actor* a, bool holdUse) { self.syncItemUse(*a, id, holdUse); }
            void onSyncSubjectFallback(int64_t id, bool holdUse) {
                auto*      a = level.fetchEntity(ActorUniqueID{id}, false);
                bool const resolved =
                    a && a != local() && a->isPlayer() && dimensionIdValue(a->getDimensionId()) == g.dimensionId;
                if (resolved) self.syncItemUse(*a, id, holdUse);
                else self.itemUse.endUse(id);
            }
            void onCommit(int commitTick, core::replay::ReplayAnimCommit const& commitPlan) {
                if (commitPlan.captureFollower)
                    visuals::noteReplaySubjectPosture(commitTick, commitPlan.snapFollower, posture);
                visuals::commitReplayEntityPoses(commitTick);
                self.committed = commitTick;
            }
        } adapter{*this, g, sampler.store, level, hasSubject, posture};

        // Between ticks invalidate only the baseline; finish owns track removal.
        core::replay::ReplayAnimTickInput const input{
            .guardChanged       = guard != g,
            .storeChanged       = source.lock() != sampler.store,
            .tick               = tick,
            .committedTick      = committed,
            .bulkCatchUp        = bulkCatchUp,
            .hold               = hold,
            .itemUseReady       = true,
            .subjectId          = subjectId,
            .hasFollowerSubject = hasSubject,
            .followerIsPlayer   = player,
            .followerIsRecorder = recorder,
            .allowSubjectSync   = true,
            .dropOnHold         = false,
        };
        // coordinateReplayAnimTick invokes core::replay::finishReplayTrack for each active track.
        static_assert(requires(
            core::replay::ReplayTrackState&             trackState,
            core::replay::ReplayAnimSyncDecision const& decision,
            int                                         trackTick,
            bool                                        flag
        ) { core::replay::finishReplayTrack(trackState, decision, trackTick, flag, flag, flag, flag, flag); });
        auto const result = core::replay::coordinateReplayAnimTick(tracks, itemUse, input, adapter);
        if (result.plan.beginTick) {
            level.forEachPlayer([&](Player& p) {
                if (&p != local() && dimensionIdValue(p.getDimensionId()) == g.dimensionId) {
                    syncSleeping(p, p.getOrCreateUniqueID().rawID);
                }
                return true;
            });
            for (auto it = savedStandingHeightOffsets.begin(); it != savedStandingHeightOffsets.end();) {
                auto* a = level.fetchEntity(ActorUniqueID{it->first}, false);
                if (!a || a == local() || !a->isPlayer() || dimensionIdValue(a->getDimensionId()) != g.dimensionId) {
                    it = savedStandingHeightOffsets.erase(it);
                } else {
                    ++it;
                }
            }
        }
        return result;
    }
};

Status applyEntityMoveSample(Context& c, WorldGuard g, ReplayAnimations& anim, core::format::EntityMoveSample const& s) {
    WORLD_GUARD();
    auto* a = local()->getLevel().fetchEntity(ActorUniqueID{s.actorUniqueId}, false);
    if (!a || a->getDimensionId() != local()->getDimensionId()) return stale(__func__);
    if (!finite({s.x, s.y, s.z}) || !finite({s.pitch, s.yaw, s.headYaw}) || !std::isfinite(s.bodyYaw))
        return invalid(__func__);
    if (a == local()) return stale(__func__);
    anim.sync(c, g);
    if (a->isPlayer()) anim.syncSleeping(*a, s.actorUniqueId);
    auto const prev = a->getPosition();
    bool const riding = compat::isActorRiding(*a);
    pinMotion(*a, {s.x, s.y, s.z}, prev, {s.pitch, s.yaw}, s.headYaw, s.bodyYaw, riding);
    syncGround(*a, s.onGround);
    auto const key = renderKey(*a);
    if (!key) return okStatus();
    auto [it, inserted] = anim.tracks.try_emplace(s.actorUniqueId, AnimationTrack{*key});
    auto& track = it->second;
    auto const action = core::replay::planReplayTrack(true, inserted || track.key == *key, true);
    if (action == core::replay::ReplayTrackAction::Replace) {
        visuals::removeReplayEntityWalkAnimation(track.key);
        anim.itemUse.endUse(s.actorUniqueId);
        track = AnimationTrack{*key};
    }
    auto const move = core::replay::beginReplayMove(track.state, s.isPlayer, s.isPlayer && a->isPlayer(), s.onGround);
    if (move.stepGlide) stepGlide(*a, false);
    if (!move.firstMove) return okStatus();
    // The pose store supplies the final tick number at commit (seek may coalesce samples).
    auto const walk = core::replay::stepReplayMoveWalk(
        track.state, s.x - prev.x, s.z - prev.z, /*hasPrev=*/true, riding, anim.committed
    );
    publishWalk(*a, track, walk);
    return okStatus();
}
Status resetEntityInterpolation(Context& c, WorldGuard g, ReplayAnimations& anim, uint64_t id) {
    WORLD_GUARD();
    auto& l = local()->getLevel();
    auto* a = l.getRuntimeEntity(ActorRuntimeID{id}, false);
    if (!a || a->getDimensionId() != local()->getDimensionId()) return stale(__func__);
    auto strict = l.fetchStrictEntity(a->getOrCreateUniqueID(), false);
    auto entity = *strict.mEntity;
    if (!entity.isNull()) visuals::removeReplayEntityPose({strict.mRegistryId, entity.mRawId});
    auto const uid = a->getOrCreateUniqueID().rawID;
    anim.restoreAndClearSleeping(*a, uid);
    anim.itemUse.endUse(uid);
    anim.tracks.erase(uid);
    constexpr auto plan = core::replay::makeResetClearPlan();
    if (auto* walk = compat::walkAnimationComponent(*a)) {
        if (plan.zeroWalkAnim) {
            walk->mWalkAnimSpeedO = 0.0f;
            walk->mWalkAnimSpeed  = 0.0f;
            walk->mWalkAnimPos    = 0.0f;
        }
        if (plan.zeroMovementThisTick) walk->mMovementThisTick = 0.0f;
    }
    auto& parts = a->mBuiltInComponents;
    if (plan.syncPosPrev) parts->mStateVectorComponent->mPosPrev = a->getPosition();
    if (plan.syncRotPrev) parts->mActorRotationComponent->mRotPrev = a->getRotation();
    if (auto i = a->getEntityContext().tryGetComponent<MovementInterpolatorComponent>()) {
        if (plan.syncInterpTarget) {
            *i->mPos = a->getPosition();
            *i->mRot = a->getRotation();
        }
        if (plan.clearInterpSteps) {
            i->mPositionSteps = 0;
            i->mRotationSteps = 0;
            i->mHeadYawSteps  = 0;
        }
    }
    if (plan.clearCorrectedFlag) a->getEntityContext().removeComponent<MovementWasCorrectedComponent>();
    return okStatus();
}
Status finishReplayActorTick(Context& c, WorldGuard g, ReplayAnimations& anim, bool bulkCatchUp) {
    WORLD_GUARD();
    if (!anim.sync(c, g, bulkCatchUp, false).ready) return unavailable(__func__);
    return okStatus();
}

Status holdItemUseBetweenTicks(Context& c, WorldGuard g, ReplayAnimations& anim) {
    WORLD_GUARD();
    if (!anim.sync(c, g, std::nullopt, true).ready) return unavailable(__func__);
    return okStatus();
}

void setEntityPoseSampler(Context& c, core::replay::EntityPoseSampler sampler) noexcept {
    std::lock_guard lock(c.mutex);
    c.entityPoseSampler = sampler;
}

} // namespace actor
} // namespace
#undef WORLD_GUARD
} // namespace playback::game::world

namespace playback::platform::windows::drivers {
class WindowsWorldActorDriver final : public game::IActorAccessCap {
    game::Context&                       mContext;
    game::world::actor::ReplayAnimations mAnimations;

public:
    explicit WindowsWorldActorDriver(game::Context& c) : mContext(c) {}

    void setEntityPoseSampler(core::replay::EntityPoseSampler sampler) noexcept override {
        game::world::actor::setEntityPoseSampler(mContext, std::move(sampler));
    }
    game::Result<game::world::ActorCaptureBatch> captureActorStates(
        game::WorldGuard guard, game::world::ActorCaptureOptions const& options
    ) override {
        return game::world::actor::captureActorStates(mContext, guard, options);
    }
    game::Result<std::optional<game::ActorState>> readLocalActor(game::WorldGuard guard, game::ActorDetail detail) override {
        return game::world::actor::readLocalActor(mContext, guard, detail);
    }
    game::Result<std::vector<game::ActorKey>> enumerateActors(game::WorldGuard guard) override {
        return game::world::actor::enumerateActors(mContext, guard);
    }
    game::Result<std::optional<game::ActorState>> readActorState(
        game::WorldGuard guard, game::ActorKey key, game::ActorDetail detail
    ) override {
        return game::world::actor::readActorState(mContext, guard, key, detail);
    }
    game::Result<std::vector<game::Packet>> readInventoryAndHud(game::WorldGuard guard, game::ActorKey key) override {
        return game::world::actor::readInventoryAndHud(mContext, guard, key);
    }
    game::Result<std::vector<game::Packet>> readLocalInventoryAndHud(game::WorldGuard guard, game::ActorKey key) override {
        return game::world::actor::readInventoryAndHud(mContext, guard, key, false);
    }
    game::Result<std::string> serializeItemRegistry(game::WorldGuard guard) override {
        return game::world::actor::serializeItemRegistry(mContext, guard);
    }
    game::Status applyEntityMoveSample(game::WorldGuard guard, core::format::EntityMoveSample const& sample) override {
        return game::world::actor::applyEntityMoveSample(mContext, guard, mAnimations, sample);
    }
    game::Status resetEntityInterpolation(game::WorldGuard guard, std::uint64_t runtimeId) override {
        return game::world::actor::resetEntityInterpolation(mContext, guard, mAnimations, runtimeId);
    }
    // Called after the pose commit once the shared actor capability exposes the tick boundary.
    game::Status finishReplayActorTick(game::WorldGuard guard, bool bulkCatchUp) override {
        return game::world::actor::finishReplayActorTick(mContext, guard, mAnimations, bulkCatchUp);
    }
    game::Status holdItemUseBetweenTicks(game::WorldGuard guard) override {
        return game::world::actor::holdItemUseBetweenTicks(mContext, guard, mAnimations);
    }
};

std::unique_ptr<game::IActorAccessCap> makeWorldActorDriver(game::Context& c) {
    return std::make_unique<WindowsWorldActorDriver>(c);
}
} // namespace playback::platform::windows::drivers

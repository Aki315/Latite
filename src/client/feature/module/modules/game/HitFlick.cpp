#include "pch.h"
#include "HitFlick.h"

#include "client/event/events/AttackEvent.h"
#include "client/event/events/LeaveGameEvent.h"
#include "client/event/events/PacketReceiveEvent.h"
#include "client/event/events/TickEvent.h"
#include "client/event/events/UpdatePlayerCameraEvent.h"
#include "mc/common/client/game/ClientInstance.h"
#include "mc/common/network/packet/ActorEventPacket.h"
#include "mc/common/world/Minecraft.h"
#include "mc/common/world/actor/Actor.h"
#include "mc/common/world/level/Level.h"
#include "util/FlickDirection.h"

#include <algorithm>
#include <cmath>

namespace {
    constexpr float RAD_TO_DEG = 180.f / pi_f;
    constexpr size_t MAX_PENDING_HITS = 4;

    float wrapYaw(float yaw) {
        return std::remainder(yaw, 360.f);
    }

    int msSetting(ValueType const& setting, int lo, int hi) {
        return std::clamp(static_cast<int>(std::get<FloatValue>(setting).value), lo, hi);
    }

    // Looks the target up again by runtime id instead of trusting a pointer saved earlier.
    SDK::Actor* findActor(uint64_t runtimeId) {
        auto* client = SDK::ClientInstance::get();
        auto* level = (client && client->minecraft) ? client->minecraft->getLevel() : nullptr;
        if (!level) return nullptr;

        for (auto* actor : level->getRuntimeActorList()) {
            if (actor && actor->getRuntimeID() == runtimeId) return actor;
        }
        return nullptr;
    }

    // Returns the movement heading expressed using the local player's yaw as Y:
    // forward = Y, right = Y + 90, left = Y - 90, backward = Y +/- 180.
    // Returns false when there is no usable horizontal motion.
    bool movementYaw(Vec3 const& movement, float facingYaw, float& outYaw) {
        const float horizontalLengthSq = movement.x * movement.x + movement.z * movement.z;
        if (horizontalLengthSq < 0.0001f) {
            return false;
        }

        const float facingRad = facingYaw * (pi_f / 180.f);

        // Bedrock yaw convention: yaw 0 faces +Z; positive yaw turns toward -X.
        const float forwardX = -std::sin(facingRad);
        const float forwardZ =  std::cos(facingRad);
        const float rightX   = -std::cos(facingRad);
        const float rightZ   = -std::sin(facingRad);

        const float forwardAmount = movement.x * forwardX + movement.z * forwardZ;
        const float rightAmount   = movement.x * rightX + movement.z * rightZ;
        const float relativeYaw = std::atan2(rightAmount, forwardAmount) * RAD_TO_DEG;

        outYaw = wrapYaw(facingYaw + relativeYaw);
        return true;
    }
}

HitFlick::HitFlick()
    : Module("HitFlick", LocalizeString::get("client.module.hitFlick.name"),
             LocalizeString::get("client.module.hitFlick.desc"), GAME, nokeybind) {
    direction.addEntry(EnumEntry { FlickDirection::Left, LocalizeString::get("client.module.hitFlick.direction.left.name") });
    direction.addEntry(EnumEntry { FlickDirection::Right, LocalizeString::get("client.module.hitFlick.direction.right.name") });
    direction.addEntry(EnumEntry { FlickDirection::Back, LocalizeString::get("client.module.hitFlick.direction.back.name") });
    direction.addEntry(EnumEntry { FlickDirection::TargetMovement,
                                   LocalizeString::get("client.module.hitFlick.direction.target.name") });
    addEnumSetting("direction", LocalizeString::get("client.module.hitFlick.direction.name"),
                   LocalizeString::get("client.module.hitFlick.direction.desc"), direction);
    addSliderSetting("flickAngle", LocalizeString::get("client.module.hitFlick.flickAngle.name"),
                     LocalizeString::get("client.module.hitFlick.flickAngle.desc"), flickAngle, FloatValue(10.f),
                     FloatValue(180.f), FloatValue(5.f));
    addSliderSetting("flickDuration", LocalizeString::get("client.module.hitFlick.flickDuration.name"),
                     LocalizeString::get("client.module.hitFlick.flickDuration.desc"), flickDuration,
                     FloatValue(40.f), FloatValue(500.f), FloatValue(10.f));
    addSliderSetting("hitWindow", LocalizeString::get("client.module.hitFlick.hitWindow.name"),
                     LocalizeString::get("client.module.hitFlick.hitWindow.desc"), hitWindow,
                     FloatValue(200.f), FloatValue(1500.f), FloatValue(50.f));
    addSliderSetting("sampleDelay", LocalizeString::get("client.module.hitFlick.sampleDelay.name"),
                     LocalizeString::get("client.module.hitFlick.sampleDelay.desc"), sampleDelay,
                     FloatValue(0.f), FloatValue(150.f), FloatValue(10.f));
    addSliderSetting("returnSmoothing", LocalizeString::get("client.module.hitFlick.returnSmoothing.name"),
                     LocalizeString::get("client.module.hitFlick.returnSmoothing.desc"), returnSmoothing,
                     FloatValue(0.f), FloatValue(200.f), FloatValue(10.f));

    listen<AttackEvent>(static_cast<EventListenerFunc>(&HitFlick::onAttack));
    listen<PacketReceiveEvent>(static_cast<EventListenerFunc>(&HitFlick::onPacketReceive));
    listen<TickEvent>(static_cast<EventListenerFunc>(&HitFlick::onTick));
    listen<UpdatePlayerCameraEvent>(static_cast<EventListenerFunc>(&HitFlick::onCameraUpdate));
    listen<LeaveGameEvent>(static_cast<EventListenerFunc>(&HitFlick::onLeaveGame));
}

void HitFlick::onEnable() {
    clearState(false);
}

void HitFlick::onDisable() {
    clearState(true);
}

void HitFlick::onAttack(Event& evGeneric) {
    auto& ev = reinterpret_cast<AttackEvent&>(evGeneric);
    auto* client = SDK::ClientInstance::get();
    auto* localPlayer = client ? client->getLocalPlayer() : nullptr;
    auto* target = ev.getActor();

    if (!localPlayer || !target || target == localPlayer || !target->isPlayer()) {
        return;
    }

    // AttackEvent is dispatched immediately before Actor::attack. Wait for the
    // matching server hurt animation so misses do not trigger the flick.
    // Only the runtime id is stored; the pointer is looked up again when needed.
    const uint64_t id = target->getRuntimeID();
    const auto now = std::chrono::steady_clock::now();

    // A new swing at the same player replaces his older entry; swings at other
    // players are kept, so hitting two people in a row no longer drops the first hit.
    std::erase_if(pendingHits, [&](PendingHit const& hit) { return hit.runtimeId == id; });
    if (pendingHits.size() >= MAX_PENDING_HITS) {
        pendingHits.erase(pendingHits.begin());
    }
    pendingHits.push_back({ id, now });
}

bool HitFlick::startFlick(uint64_t runtimeId, std::chrono::steady_clock::time_point now) {
    auto* client = SDK::ClientInstance::get();
    auto* localPlayer = client ? client->getLocalPlayer() : nullptr;
    if (!localPlayer) {
        return false;
    }

    const Vec2 currentRotation = localPlayer->getRot();
    const int mode = direction.getSelectedKey();
    float yaw = 0.f;

    if (mode == FlickDirection::TargetMovement) {
        auto* target = findActor(runtimeId);
        if (!target) {
            return false;
        }

        // Prefer the target's velocity. If it has not been updated yet, use the
        // displacement since its previous position as a fallback.
        Vec3 movement = target->getVelocity();
        if (movement.x * movement.x + movement.z * movement.z < 0.0001f) {
            movement = target->getPos() - target->getPosOld();
        }

        if (!movementYaw(movement, currentRotation.y, yaw)) {
            // The target is not moving, so there is nothing to flick toward.
            return false;
        }
    } else {
        // Left, Right or Back: relative to where you are facing, whatever the hit player does.
        const float angle = std::clamp(std::get<FloatValue>(flickAngle).value, 10.f, 180.f);
        if (!FlickDirection::fixedYaw(mode, currentRotation.y, angle, yaw)) {
            return false;
        }
    }

    flickPitch = currentRotation.x;
    flickYaw = yaw;
    flickEnd = now + std::chrono::milliseconds(msSetting(flickDuration, 40, 500));
    flickActive = true;

    // Apply the same yaw to the local head. The camera override below keeps
    // the view aligned for the short flick window without changing movement yaw.
    localPlayer->setYHeadRotations(flickYaw, flickYaw);
    return true;
}

void HitFlick::onPacketReceive(Event& evGeneric) {
    auto& ev = reinterpret_cast<PacketReceiveEvent&>(evGeneric);
    auto* packet = ev.getPacket();

    if (pendingHits.empty() || !packet || packet->getID() != SDK::PacketID::ACTOR_EVENT) {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    const auto window = std::chrono::milliseconds(msSetting(hitWindow, 200, 1500));
    std::erase_if(pendingHits, [&](PendingHit const& hit) { return now - hit.time > window; });
    if (pendingHits.empty()) {
        return;
    }

    auto* actorEvent = static_cast<SDK::ActorEventPacket*>(packet);
    if (actorEvent->eventID != SDK::ActorEventID::HURT_ANIMATION) {
        return;
    }

    auto hit = std::find_if(pendingHits.begin(), pendingHits.end(),
                            [&](PendingHit const& h) { return h.runtimeId == actorEvent->runtimeID; });
    if (hit == pendingHits.end()) {
        return;
    }

    const uint64_t id = hit->runtimeId;
    pendingHits.erase(hit);

    // The delay only exists to catch the knockback when following the target's movement; the fixed directions don't need it.
    const int delayMs = direction.getSelectedKey() == FlickDirection::TargetMovement ? msSetting(sampleDelay, 0, 150) : 0;
    if (delayMs <= 0) {
        startFlick(id, now);
        return;
    }

    // Read the movement a little later, so it includes the knockback instead of the pre-hit motion.
    sampling = true;
    samplingRuntimeId = id;
    sampleAt = now + std::chrono::milliseconds(delayMs);
}

void HitFlick::onTick(Event&) {
    const auto now = std::chrono::steady_clock::now();
    auto* client = SDK::ClientInstance::get();
    auto* localPlayer = client ? client->getLocalPlayer() : nullptr;

    const auto window = std::chrono::milliseconds(msSetting(hitWindow, 200, 1500));
    std::erase_if(pendingHits, [&](PendingHit const& hit) { return now - hit.time > window; });

    if (sampling && now >= sampleAt) {
        sampling = false;
        startFlick(samplingRuntimeId, now);
    }

    if (!flickActive) {
        return;
    }

    if (!localPlayer || now >= flickEnd) {
        flickActive = false;
        if (localPlayer) {
            const float yaw = localPlayer->getRot().y;
            localPlayer->setYHeadRotations(yaw, yaw);
        }
        return;
    }

    localPlayer->setYHeadRotations(flickYaw, flickYaw);
}

void HitFlick::onCameraUpdate(Event& evGeneric) {
    const auto now = std::chrono::steady_clock::now();
    if (!flickActive || now >= flickEnd) {
        return;
    }

    float yaw = flickYaw;
    float pitch = flickPitch;

    // Optional: ease back to the real view over the last part of the flick instead of snapping.
    const int smoothMs = msSetting(returnSmoothing, 0, 200);
    if (smoothMs > 0) {
        const float remainingMs = std::chrono::duration<float, std::milli>(flickEnd - now).count();
        if (remainingMs < static_cast<float>(smoothMs)) {
            auto* client = SDK::ClientInstance::get();
            auto* localPlayer = client ? client->getLocalPlayer() : nullptr;
            if (localPlayer) {
                const float t = 1.f - remainingMs / static_cast<float>(smoothMs);
                const float ease = t * t * (3.f - 2.f * t);
                const Vec2 real = localPlayer->getRot();
                yaw = flickYaw + wrapYaw(real.y - flickYaw) * ease;
                pitch = flickPitch + (real.x - flickPitch) * ease;
            }
        }
    }

    auto& ev = reinterpret_cast<UpdatePlayerCameraEvent&>(evGeneric);
    ev.setViewAngles(Vec2(pitch, yaw));
}

void HitFlick::onLeaveGame(Event&) {
    clearState(true);
}

void HitFlick::clearState(bool restoreHead) {
    pendingHits.clear();
    sampling = false;
    samplingRuntimeId = 0;
    sampleAt = {};
    flickActive = false;
    flickEnd = {};

    if (!restoreHead) {
        return;
    }

    auto* client = SDK::ClientInstance::get();
    auto* localPlayer = client ? client->getLocalPlayer() : nullptr;
    if (localPlayer) {
        const float yaw = localPlayer->getRot().y;
        localPlayer->setYHeadRotations(yaw, yaw);
    }
}

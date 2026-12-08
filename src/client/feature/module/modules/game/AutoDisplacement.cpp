#include "pch.h"
#include "AutoDisplacement.h"

#include "client/event/events/AttackEvent.h"
#include "client/event/events/ClickEvent.h"
#include "client/event/events/FocusLostEvent.h"
#include "client/event/events/KeyUpdateEvent.h"
#include "client/event/events/LeaveGameEvent.h"
#include "client/event/events/PacketReceiveEvent.h"
#include "client/event/events/SendPacketEvent.h"
#include "client/event/events/UpdatePlayerCameraEvent.h"
#include "client/misc/Notifications.h"
#include "mc/common/network/packet/ActorEventPacket.h"
#include "mc/common/world/level/HitResult.h"
#include "mc/common/world/level/Level.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <sstream>
#include <iomanip>

namespace {
    // Public Bedrock protocol packet ids (not game offsets). SDK::PacketID has no entries for them, and the SDK
    // has no struct layouts for these packets, so they are only used to identify/log packets, never to read or
    // modify their payload.
    constexpr uint8_t kPacketMovePlayer = 0x13;
    constexpr uint8_t kPacketInventoryTransaction = 0x1E;
    constexpr uint8_t kPacketPlayerAuthInput = 0x90;

    // Minimum/maximum tail so a mis-set slider cannot leave the override stuck or make it useless.
    constexpr float kMinTailMs = 50.f;
    constexpr float kMaxTailMs = 500.f;

    // How old the cached camera quaternion may be when the save key is pressed.
    constexpr auto kLookMaxAge = std::chrono::milliseconds(250);

    std::string_view hitTypeName(SDK::HitType t) {
        switch (t) {
        case SDK::HitType::ENTITY: return "ENTITY";
        case SDK::HitType::BLOCK: return "BLOCK";
        case SDK::HitType::AIR: return "AIR";
        }
        return "?";
    }
}

template<typename... Args>
void AutoDisplacement::diag(std::string_view fmt, Args&&... args) {
    if (!std::get<BoolValue>(diagnostics).value) return;
    Logger::Info(fmt, std::forward<Args>(args)...);
}

AutoDisplacement::AutoDisplacement()
    : Module("AutoDisplacement", LocalizeString::get("client.module.autoDisplacement.name"),
             LocalizeString::get("client.module.autoDisplacement.desc"), GAME, nokeybind) {
    applyModeData.addEntry({ 0, LocalizeString::get("client.module.autoDisplacement.applyMode.whileHeld.name"),
                             LocalizeString::get("client.module.autoDisplacement.applyMode.whileHeld.desc") });
    applyModeData.addEntry({ 1, LocalizeString::get("client.module.autoDisplacement.applyMode.onAttack.name"),
                             LocalizeString::get("client.module.autoDisplacement.applyMode.onAttack.desc") });

    addSetting("saveDirectionKey", LocalizeString::get("client.module.autoDisplacement.saveDirectionKey.name"),
               LocalizeString::get("client.module.autoDisplacement.saveDirectionKey.desc"), saveDirectionKey);
    addSetting("activationKey", LocalizeString::get("client.module.autoDisplacement.activationKey.name"),
               LocalizeString::get("client.module.autoDisplacement.activationKey.desc"), activationKey);
    addEnumSetting("applyMode", LocalizeString::get("client.module.autoDisplacement.applyMode.name"),
                   LocalizeString::get("client.module.autoDisplacement.applyMode.desc"), applyModeData);
    addSliderSetting("holdAfterMs", LocalizeString::get("client.module.autoDisplacement.holdAfter.name"),
                     LocalizeString::get("client.module.autoDisplacement.holdAfter.desc"), holdAfterMs,
                     FloatValue(kMinTailMs), FloatValue(kMaxTailMs), FloatValue(10.f));
    addSetting("playersOnly", LocalizeString::get("client.module.autoDisplacement.playersOnly.name"),
               LocalizeString::get("client.module.autoDisplacement.playersOnly.desc"), playersOnly);
    addSetting("useCameraAngles", LocalizeString::get("client.module.autoDisplacement.useCameraAngles.name"),
               LocalizeString::get("client.module.autoDisplacement.useCameraAngles.desc"), useCameraAngles);
    addSetting("syncHead", LocalizeString::get("client.module.autoDisplacement.syncHead.name"),
               LocalizeString::get("client.module.autoDisplacement.syncHead.desc"), syncHead);
    addSetting("notifyOnSave", LocalizeString::get("client.module.autoDisplacement.notifySave.name"),
               LocalizeString::get("client.module.autoDisplacement.notifySave.desc"), notifyOnSave);
    addSetting("diagnostics", LocalizeString::get("client.module.autoDisplacement.diagnostics.name"),
               LocalizeString::get("client.module.autoDisplacement.diagnostics.desc"), diagnostics);

    listen<KeyUpdateEvent>(static_cast<EventListenerFunc>(&AutoDisplacement::onKeyUpdate));
    listen<ClickEvent>(static_cast<EventListenerFunc>(&AutoDisplacement::onClick));
    listen<AttackEvent>(static_cast<EventListenerFunc>(&AutoDisplacement::onAttack));
    // Priority -100: listeners run in descending priority and the last setViewAngles() wins, so this module
    // overrides Freelook / HitFlick (priority 0) regardless of module registration order.
    listen<UpdatePlayerCameraEvent>(static_cast<EventListenerFunc>(&AutoDisplacement::onCameraUpdate), false, -100);
    listen<FocusLostEvent>(static_cast<EventListenerFunc>(&AutoDisplacement::onFocusLost), true);
    listen<LeaveGameEvent>(static_cast<EventListenerFunc>(&AutoDisplacement::onLeaveGame), true);
    listen<SendPacketEvent>(static_cast<EventListenerFunc>(&AutoDisplacement::onSendPacket));
    listen<PacketReceiveEvent>(static_cast<EventListenerFunc>(&AutoDisplacement::onPacketReceive));
}

void AutoDisplacement::onEnable() {
    resetInput();
}

void AutoDisplacement::onDisable() {
    // The camera listener is no longer called, so the player rotation follows the camera again on its own.
    // Only the head needs a manual put-back, using the last real camera yaw we saw.
    if (overrideApplied && haveLook) {
        restoreHead(UpdatePlayerCameraEvent::decodeLookAngles(lastLookAngles).y);
    }
    resetInput();
    overrideApplied = false;
    headRestorePending = false;
    haveLook = false;
}

// ---------------------------------------------------------------------------------------------------------------

AutoDisplacement::ApplyMode AutoDisplacement::applyMode() {
    return static_cast<ApplyMode>(applyModeData.getSelectedKey());
}

AutoDisplacement::Clock::duration AutoDisplacement::tailDuration() {
    const float ms = std::clamp(std::get<FloatValue>(holdAfterMs).value, kMinTailMs, kMaxTailMs);
    return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float, std::milli>(ms));
}

bool AutoDisplacement::cursorGrabbed() {
    auto* ci = SDK::ClientInstance::get();
    if (!ci || !ci->minecraftGame) return false;
    return ci->minecraftGame->isCursorGrabbed();
}

bool AutoDisplacement::windowWanted(Clock::time_point now) {
    if (!hasSavedYaw) return false;

    bool wanted = false;
    if (now < holdUntil) {
        wanted = true;
    } else if (activationHeld) {
        wanted = applyMode() == ApplyMode::WhileHeld || attackButtonDown;
    }
    // Never replace the yaw while a menu/chat/inventory has the cursor.
    return wanted && cursorGrabbed();
}

void AutoDisplacement::extendWindow(Clock::time_point now) {
    holdUntil = std::max(holdUntil, now + tailDuration());
}

void AutoDisplacement::setActivation(bool down, Clock::time_point now) {
    if (down == activationHeld) return;
    activationHeld = down;
    if (!down && overrideApplied) {
        // Keep the saved yaw on the wire a little longer so an attack that is still in flight is covered.
        extendWindow(now);
    }
    diag("[AutoDisplacement] activation key {}", down ? "DOWN" : "UP");
}

void AutoDisplacement::resetInput() {
    activationHeld = false;
    saveKeyDown = false;
    attackButtonDown = false;
    holdUntil = {};
}

void AutoDisplacement::restoreHead(float yaw) {
    if (!std::get<BoolValue>(syncHead).value) return;
    auto* lp = SDK::ClientInstance::get() ? SDK::ClientInstance::get()->getLocalPlayer() : nullptr;
    if (!lp) return;
    lp->setYHeadRotations(yaw, yaw);
}

void AutoDisplacement::saveDirection(Clock::time_point now) {
    float yaw = 0.f;
    const char* source = "camera";

    if (std::get<BoolValue>(useCameraAngles).value && haveLook && (now - lastLookTime) < kLookMaxAge) {
        yaw = UpdatePlayerCameraEvent::decodeLookAngles(lastLookAngles).y;
    } else {
        auto* ci = SDK::ClientInstance::get();
        auto* lp = ci ? ci->getLocalPlayer() : nullptr;
        if (!lp || !lp->actorRotation) return;
        if (overrideApplied) {
            // The player rotation currently holds the saved yaw, so it cannot tell us where the player looks.
            Latite::getNotifications().push(LocalizeString::get("client.module.autoDisplacement.saveBlocked"));
            return;
        }
        yaw = lp->getRot().y;
        source = "player";
    }

    savedYaw = std::remainder(yaw, 360.f);
    hasSavedYaw = true;
    diag("[AutoDisplacement] saved yaw {:.2f} (source: {})", savedYaw, source);

    if (std::get<BoolValue>(notifyOnSave).value) {
        std::wostringstream num;
        num << std::fixed << std::setprecision(1) << savedYaw;
        Latite::getNotifications().push(
            util::FormatWString(LocalizeString::get("client.module.autoDisplacement.saved"), { num.str() }));
    }
}

// ---------------------------------------------------------------------------------------------------------------

void AutoDisplacement::onKeyUpdate(Event& evG) {
    auto& ev = reinterpret_cast<KeyUpdateEvent&>(evG);
    const int key = ev.getKey();
    const int saveKey = std::get<KeyValue>(saveDirectionKey).value;
    const int holdKey = std::get<KeyValue>(activationKey).value;
    if (key != saveKey && key != holdKey) return;

    const auto now = Clock::now();

    if (!cursorGrabbed()) {
        // A key-up that arrives while a menu has the cursor must not leave the activation stuck.
        saveKeyDown = false;
        setActivation(false, now);
        return;
    }

    if (key == saveKey) {
        const bool pressed = ev.isDown() && !saveKeyDown;
        saveKeyDown = ev.isDown();
        if (pressed) saveDirection(now);
    }
    if (key == holdKey) {
        setActivation(ev.isDown(), now);
    }
}

void AutoDisplacement::onClick(Event& evG) {
    auto& ev = reinterpret_cast<ClickEvent&>(evG);
    if (ev.getClickType() != ClickEvent::ClickType::Left) return;
    attackButtonDown = ev.isDown() != 0 && cursorGrabbed();
}

void AutoDisplacement::onAttack(Event& evG) {
    // Dispatched BEFORE the original Actor::attack runs. That is the earliest point the module learns about an
    // attack, which is what we want: it only extends the window, it never changes the yaw itself.
    if (!hasSavedYaw) return;

    const auto now = Clock::now();
    if (!activationHeld && now >= holdUntil) return;

    auto& ev = reinterpret_cast<AttackEvent&>(evG);
    SDK::Actor* target = ev.getActor();
    auto* ci = SDK::ClientInstance::get();
    auto* lp = ci ? ci->getLocalPlayer() : nullptr;
    if (!target || target == lp) return;
    if (std::get<BoolValue>(playersOnly).value && !target->isPlayer()) return;

    extendWindow(now);

    if (std::get<BoolValue>(diagnostics).value) {
        const double lead = overrideApplied
            ? std::chrono::duration<double, std::milli>(now - overrideStart).count()
            : -1.0;
        lastAttackTicks.store(now.time_since_epoch().count());
        lastAttackTarget.store(target->getRuntimeID());
        Logger::Info("[AutoDisplacement] ATTACK target={} override_active={} lead_ms={:.0f} player_yaw={:.1f} saved_yaw={:.1f}",
                     target->getRuntimeID(), overrideApplied, lead, lp && lp->actorRotation ? lp->getRot().y : 0.f,
                     savedYaw);
    }
}

void AutoDisplacement::onCameraUpdate(Event& evG) {
    auto& ev = reinterpret_cast<UpdatePlayerCameraEvent&>(evG);
    const auto now = Clock::now();

    const bool useCam = std::get<BoolValue>(useCameraAngles).value;
    const std::optional<Vec4> raw = useCam ? ev.getRawLookAngles() : std::nullopt;
    if (raw) {
        lastLookAngles = *raw;
        lastLookTime = now;
        haveLook = true;
    }

    if (!windowWanted(now)) {
        if (overrideApplied) {
            // First update without override: the player rotation is rewritten from the real camera now.
            overrideApplied = false;
            headRestorePending = std::get<BoolValue>(syncHead).value;
            diag("[AutoDisplacement] override OFF after {:.0f} ms",
                 std::chrono::duration<double, std::milli>(now - overrideStart).count());
        } else if (headRestorePending) {
            // Second update: the previous call already rewrote the player rotation from the camera.
            headRestorePending = false;
            auto* ci = SDK::ClientInstance::get();
            auto* lp = ci ? ci->getLocalPlayer() : nullptr;
            if (lp && lp->actorRotation) restoreHead(lp->getRot().y);
        }
        return;
    }

    auto* ci = SDK::ClientInstance::get();
    auto* lp = ci ? ci->getLocalPlayer() : nullptr;

    // Base angles: whatever an earlier listener (Freelook, HitFlick) already chose, otherwise the real camera,
    // otherwise the current player rotation. Only the yaw is replaced, so pitch stays live.
    Vec2 angles;
    if (auto earlier = ev.getNewRot()) {
        angles = *earlier;
    } else if (raw) {
        angles = UpdatePlayerCameraEvent::decodeLookAngles(*raw);
    } else if (lp && lp->actorRotation) {
        angles = lp->getRot();
    } else {
        return;
    }
    angles.y = savedYaw;
    ev.setViewAngles(angles);

    if (!overrideApplied) {
        overrideApplied = true;
        overrideStart = now;
        diag("[AutoDisplacement] override ON yaw={:.1f} (mode {})", savedYaw, static_cast<int>(applyMode()));
    }
    headRestorePending = false;

    if (lp && std::get<BoolValue>(syncHead).value) {
        lp->setYHeadRotations(savedYaw, savedYaw);
    }

    // Diagnostic: does the crosshair target survive the override? (tells us whether hit selection follows the
    // overridden player rotation or the camera)
    if (std::get<BoolValue>(diagnostics).value && now - lastCrosshairLog > std::chrono::milliseconds(100)) {
        lastCrosshairLog = now;
        SDK::HitType type = SDK::HitType::AIR;
        bool known = false;
        if (ci && ci->minecraft) {
            if (auto* level = ci->minecraft->getLevel()) {
                if (auto* hit = level->getHitResult()) {
                    type = hit->hitType;
                    known = true;
                }
            }
        }
        Logger::Info("[AutoDisplacement] crosshair during override: {}", known ? hitTypeName(type) : "n/a");
    }
}

void AutoDisplacement::onFocusLost(Event& evG) {
    (void)evG; // never cancel
    resetInput();
}

void AutoDisplacement::onLeaveGame(Event& evG) {
    (void)evG;
    resetInput();
    hasSavedYaw = false;
    overrideApplied = false;
    headRestorePending = false;
    haveLook = false;
    lastAttackTicks.store(0);
    lastAttackTarget.store(0);
}

// --- diagnostics only ------------------------------------------------------------------------------------------

void AutoDisplacement::onSendPacket(Event& evG) {
    if (!std::get<BoolValue>(diagnostics).value) return;

    auto& ev = reinterpret_cast<SendPacketEvent&>(evG);
    SDK::Packet* pkt = ev.getPacket();
    if (!pkt) return;

    const auto id = static_cast<uint8_t>(pkt->getID());
    if (id != kPacketMovePlayer && id != kPacketInventoryTransaction && id != kPacketPlayerAuthInput) return;

    const bool mainThread = Latite::isMainThread();
    const auto now = Clock::now();

    // Only log around an attack or while the override is on, otherwise every movement packet would be logged.
    const int64_t atk = lastAttackTicks.load();
    const double sinceAttack = atk ? std::chrono::duration<double, std::milli>(now - Clock::time_point(Clock::duration(atk))).count()
                                   : std::numeric_limits<double>::infinity();
    if (!(sinceAttack < 600.0) && !(mainThread && overrideApplied)) return;

    float yaw = std::numeric_limits<float>::quiet_NaN();
    if (mainThread) {
        auto* ci = SDK::ClientInstance::get();
        auto* lp = ci ? ci->getLocalPlayer() : nullptr;
        if (lp && lp->actorRotation) yaw = lp->getRot().y;
    } else if (!diagOffThreadWarned) {
        diagOffThreadWarned = true;
        Logger::Info("[AutoDisplacement] SendPacketEvent is dispatched off the game thread; yaw is not sampled there");
    }

    const char* name = id == kPacketPlayerAuthInput ? "PLAYER_AUTH_INPUT"
                       : id == kPacketMovePlayer    ? "MOVE_PLAYER"
                                                    : "INVENTORY_TRANSACTION";
    Logger::Info("[AutoDisplacement] SEND {} t={}ms since_attack={:.0f}ms player_yaw={:.1f} saved_yaw={:.1f}", name,
                 std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000000,
                 sinceAttack, yaw, savedYaw);
}

void AutoDisplacement::onPacketReceive(Event& evG) {
    if (!std::get<BoolValue>(diagnostics).value) return;
    const uint64_t target = lastAttackTarget.load();
    if (!target) return;

    auto& ev = reinterpret_cast<PacketReceiveEvent&>(evG);
    SDK::Packet* pkt = ev.getPacket();
    if (!pkt || pkt->getID() != SDK::PacketID::ACTOR_EVENT) return;

    auto* actorEvent = reinterpret_cast<SDK::ActorEventPacket*>(pkt);
    if (actorEvent->eventID != SDK::ActorEventID::HURT_ANIMATION || actorEvent->runtimeID != target) return;

    const int64_t atk = lastAttackTicks.load();
    if (!atk) return;
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - Clock::time_point(Clock::duration(atk))).count();
    Logger::Info("[AutoDisplacement] server HURT_ANIMATION for target {} {:.0f} ms after attack", target, ms);
    lastAttackTarget.store(0);
}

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
#include <cstring>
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

    // Byte offsets, from the start of the PLAYER_AUTH_INPUT packet OBJECT (vtable pointer included), of the
    // player's rotation as a (pitch, yaw) float pair. Measured with the Packet Probe on a 2026-12-08 build
    // (pitch 21/21 samples, yaw 40/40 samples). These are NOT protocol constants and may change with the game
    // version, so every write is guarded: the packet's own pitch/yaw must match the local player's rotation first.
    constexpr size_t kAuthInputPitchOffset = 0x30;
    constexpr size_t kAuthInputYawOffset = 0x34;
    constexpr float kGuardToleranceDeg = 2.f;

    // Where the head yaw MIGHT be in the packet object: the protocol order is rotation(pitch,yaw), position(3),
    // move vector(2), head yaw, which would put it at 0x30 + 8 + 12 + 8. This is an inference from the public
    // protocol order, NOT a measurement, so it is only ever written after trackHeadField() has seen it equal the
    // packet's own yaw for several packets while the yaw was changing.
    constexpr size_t kAuthInputHeadYawOffset = 0x4C;
    constexpr float kHeadMatchToleranceDeg = 0.5f;
    constexpr int kHeadVerifyStreak = 8;
    constexpr uint32_t kHeadGiveUpSamples = 400;

    // Minimum/maximum tail so a mis-set slider cannot leave the override stuck or make it useless.
    constexpr float kMinTailMs = 50.f;
    constexpr float kMaxTailMs = 500.f;

    // How old the cached camera quaternion may be when the save key is pressed.
    constexpr auto kLookMaxAge = std::chrono::milliseconds(250);

    // True when [p, p + n) is committed, readable memory (so a raw read cannot fault).
    bool accessible(const void* p, size_t n, bool write) {
        auto addr = reinterpret_cast<uintptr_t>(p);
        const auto end = addr + n;
        constexpr DWORD ok = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                             PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        constexpr DWORD okWrite = PAGE_READWRITE | PAGE_EXECUTE_READWRITE;
        while (addr < end) {
            MEMORY_BASIC_INFORMATION mbi {};
            if (!VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi))) return false;
            if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || !(mbi.Protect & ok))
                return false;
            if (write && !(mbi.Protect & okWrite)) return false;
            addr = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        }
        return true;
    }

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
    applyModeData.addEntry({ 2, LocalizeString::get("client.module.autoDisplacement.applyMode.packet.name"),
                             LocalizeString::get("client.module.autoDisplacement.applyMode.packet.desc") });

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
    auto probeSetting = addSetting("packetProbe", LocalizeString::get("client.module.autoDisplacement.packetProbe.name"),
                                   LocalizeString::get("client.module.autoDisplacement.packetProbe.desc"), packetProbe);
    probeSetting->callback = [this](Setting&) {
        resetProbe();
    };
    addSetting("packetMoveHead", LocalizeString::get("client.module.autoDisplacement.packetMoveHead.name"),
               LocalizeString::get("client.module.autoDisplacement.packetMoveHead.desc"), packetMoveHead);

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
    resetProbe();
    resetHeadField();
}

void AutoDisplacement::onDisable() {
    // The camera listener is no longer called, so the player rotation follows the camera again on its own.
    // Only the head needs a manual put-back, using the last real camera yaw we saw.
    if (overrideApplied && haveLook) {
        restoreHead(UpdatePlayerCameraEvent::decodeLookAngles(lastLookAngles).y);
    }
    if (packetHeadApplied) {
        packetHeadApplied = false;
        auto* ci = SDK::ClientInstance::get();
        auto* lp = ci ? ci->getLocalPlayer() : nullptr;
        if (lp && lp->actorRotation) lp->setYHeadRotations(lp->getRot().y, lp->getRot().y);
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
    // Packet mode never touches the player rotation or the camera: only the outgoing packet is changed.
    if (applyMode() == ApplyMode::Packet) return false;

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
    if (!down && (overrideApplied || applyMode() == ApplyMode::Packet)) {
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

    // Packet Yaw mode: optionally turn the visible head too. Never touches the camera or the player rotation.
    if (applyMode() == ApplyMode::Packet || packetHeadApplied) updatePacketHead(now);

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
    packetHeadApplied = false;
    resetHeadField();
    haveLook = false;
    lastAttackTicks.store(0);
    lastAttackTarget.store(0);
}

// --- packet yaw rewrite (Apply Mode: Packet) ---------------------------------------------------------------------

bool AutoDisplacement::packetWindowOpen(Clock::time_point now) {
    return hasSavedYaw && (activationHeld || now < holdUntil) && cursorGrabbed();
}

void AutoDisplacement::resetHeadField() {
    headFieldStreak = 0;
    headFieldFirstYaw = 0.f;
    headFieldVaried = false;
    headFieldVerified = false;
    headFieldSamples = 0;
    headFieldGaveUp = false;
}

// Local head only (called from the camera update, i.e. the game thread). While the packet window is open the
// head of the local player model is turned to the saved yaw; when it closes it is put back to the real yaw.
void AutoDisplacement::updatePacketHead(Clock::time_point now) {
    auto* ci = SDK::ClientInstance::get();
    auto* lp = ci ? ci->getLocalPlayer() : nullptr;
    if (!lp || !lp->actorRotation) return;

    const bool want = applyMode() == ApplyMode::Packet && std::get<BoolValue>(packetMoveHead).value &&
                      packetWindowOpen(now);
    if (want) {
        lp->setYHeadRotations(savedYaw, savedYaw);
        if (!packetHeadApplied) diag("[AutoDisplacement] packet head ON yaw={:.1f}", savedYaw);
        packetHeadApplied = true;
    } else if (packetHeadApplied) {
        // The player rotation was never changed in Packet mode, so it still holds the real yaw.
        packetHeadApplied = false;
        const float real = lp->getRot().y;
        lp->setYHeadRotations(real, real);
        diag("[AutoDisplacement] packet head OFF (back to {:.1f})", real);
    }
}

// Decides, from the packets themselves, whether kAuthInputHeadYawOffset really is the head-yaw field. Runs on
// the REAL values (before any rewrite): the field must equal the packet's own yaw for kHeadVerifyStreak packets
// in a row while that yaw actually changes. Yaw near 0 is skipped because zero-valued fields match by accident.
void AutoDisplacement::trackHeadField(const char* raw, float pktYaw) {
    if (headFieldVerified || headFieldGaveUp) return;
    if (std::fabs(pktYaw) <= 5.f) return;

    float head = 0.f;
    std::memcpy(&head, raw + kAuthInputHeadYawOffset, sizeof(float));
    ++headFieldSamples;

    const bool match = std::isfinite(head) && std::fabs(std::remainder(head - pktYaw, 360.f)) <= kHeadMatchToleranceDeg;
    if (!match) {
        headFieldStreak = 0;
        headFieldVaried = false;
        if (headFieldSamples >= kHeadGiveUpSamples) {
            headFieldGaveUp = true;
            Logger::Info("[AutoDisplacement] packet head field at 0x{:X} never matched the packet yaw (last {:.1f} vs "
                         "{:.1f}); only the local head will move",
                         kAuthInputHeadYawOffset, head, pktYaw);
        }
        return;
    }
    if (headFieldStreak == 0) headFieldFirstYaw = pktYaw;
    else if (std::fabs(std::remainder(pktYaw - headFieldFirstYaw, 360.f)) > 3.f) headFieldVaried = true;

    if (++headFieldStreak >= kHeadVerifyStreak && headFieldVaried) {
        headFieldVerified = true;
        Logger::Info("[AutoDisplacement] packet head-yaw field verified at 0x{:X}; it will follow the saved yaw",
                     kAuthInputHeadYawOffset);
    }
}

// Replaces the yaw inside the outgoing PLAYER_AUTH_INPUT packet with the saved yaw while the window is open.
// The player rotation, the camera and hit selection are not touched, so aiming at the enemy keeps working and
// every movement packet sent while the key is held carries the saved yaw (this removes the lead-time problem).
// The write only happens if the packet's own (pitch, yaw) at the probed offsets match the local player's rotation,
// so on a game version where the layout differs this does nothing instead of corrupting the packet.
void AutoDisplacement::rewriteAuthInput(SDK::Packet* pkt) {
    if (!hasSavedYaw) return;

    if (!Latite::isMainThread()) {
        if (!rewriteOffThreadWarned) {
            rewriteOffThreadWarned = true;
            Logger::Info("[AutoDisplacement] PLAYER_AUTH_INPUT is sent off the game thread; packet rewrite disabled");
        }
        return;
    }

    const auto now = Clock::now();
    const bool windowOpen = packetWindowOpen(now);
    const bool moveHead = std::get<BoolValue>(packetMoveHead).value;
    if (!windowOpen && !(moveHead && !headFieldVerified && !headFieldGaveUp)) return;

    auto* ci = SDK::ClientInstance::get();
    auto* lp = ci ? ci->getLocalPlayer() : nullptr;
    if (!lp || !lp->actorRotation) return;

    constexpr size_t needed = kAuthInputYawOffset + sizeof(float);
    if (!accessible(pkt, needed, true)) return;

    auto* raw = reinterpret_cast<char*>(pkt);
    float pktPitch = 0.f, pktYaw = 0.f;
    std::memcpy(&pktPitch, raw + kAuthInputPitchOffset, sizeof(float));
    std::memcpy(&pktYaw, raw + kAuthInputYawOffset, sizeof(float));

    const Vec2 real = lp->getRot();
    const bool matches = std::isfinite(pktPitch) && std::isfinite(pktYaw) &&
                         std::fabs(pktPitch - real.x) <= kGuardToleranceDeg &&
                         std::fabs(std::remainder(pktYaw - real.y, 360.f)) <= kGuardToleranceDeg;
    // Verify the head-yaw field on the real, unmodified packet (also while the window is closed).
    if (matches && moveHead && accessible(pkt, kAuthInputHeadYawOffset + sizeof(float), false)) {
        trackHeadField(raw, pktYaw);
    }
    if (!windowOpen) return;

    if (!matches) {
        if (++guardFailures <= 5) {
            Logger::Info("[AutoDisplacement] packet layout guard failed (packet pitch/yaw {:.1f}/{:.1f}, player {:.1f}/{:.1f}); "
                         "not rewriting",
                         pktPitch, pktYaw, real.x, real.y);
        }
        return;
    }

    std::memcpy(raw + kAuthInputYawOffset, &savedYaw, sizeof(float));
    if (moveHead && headFieldVerified && accessible(pkt, kAuthInputHeadYawOffset + sizeof(float), true)) {
        std::memcpy(raw + kAuthInputHeadYawOffset, &savedYaw, sizeof(float));
    }
    ++rewriteCount;
    if (rewriteCount == 1) {
        diag("[AutoDisplacement] packet rewrite active: first PLAYER_AUTH_INPUT yaw {:.1f} -> {:.1f}", pktYaw, savedYaw);
    }
}

// --- diagnostics only ------------------------------------------------------------------------------------------

void AutoDisplacement::resetProbe() {
    probeYawHits.fill(0);
    probePitchHits.fill(0);
    probeYawSamples = probePitchSamples = probeSeen = 0;
    probeDone = false;
}

// Read-only. Looks for 4-byte-aligned float fields in the first 0x200 bytes of the outgoing PLAYER_AUTH_INPUT
// packet object whose value equals the local player's current yaw (rotation.y) / pitch (rotation.x). Nothing is
// written. The packet is built a moment before it is sent, so a small tolerance is used and the result is the
// tally over many samples: a real field matches in (nearly) every sample, a coincidence does not.
void AutoDisplacement::probeAuthInput(SDK::Packet* pkt) {
    if (probeDone || !pkt || !Latite::isMainThread()) return;
    if (++probeSeen % 3 != 0) return; // ~every 150 ms

    auto* ci = SDK::ClientInstance::get();
    auto* lp = ci ? ci->getLocalPlayer() : nullptr;
    if (!lp || !lp->actorRotation) return;
    const float pitch = lp->getRot().x;
    const float yaw = lp->getRot().y;
    const bool useYaw = std::fabs(yaw) > 1.f;
    const bool usePitch = std::fabs(pitch) > 1.f && std::fabs(pitch - yaw) > 1.f;
    if (!useYaw && !usePitch) return; // zero-ish values match unrelated zero fields

    size_t bytes = kProbeFloats * sizeof(float);
    while (bytes >= 0x40 && !accessible(pkt, bytes, false)) bytes /= 2;
    if (bytes < 0x40) {
        Logger::Info("[AutoDisplacement] probe: packet memory is not readable, skipping");
        return;
    }

    float buf[kProbeFloats];
    std::memcpy(buf, pkt, bytes);
    const size_t n = bytes / sizeof(float);
    constexpr float tol = 0.25f;

    std::string yawOffs, pitchOffs;
    for (size_t i = 0; i < n; ++i) {
        if (!std::isfinite(buf[i])) continue;
        if (useYaw && std::fabs(buf[i] - yaw) < tol) {
            ++probeYawHits[i];
            yawOffs += std::format(" 0x{:X}", i * 4);
        }
        if (usePitch && std::fabs(buf[i] - pitch) < tol) {
            ++probePitchHits[i];
            pitchOffs += std::format(" 0x{:X}", i * 4);
        }
    }
    if (useYaw) ++probeYawSamples;
    if (usePitch) ++probePitchSamples;

    Logger::Info("[AutoDisplacement] probe sample yaw={:.2f} pitch={:.2f} scanned=0x{:X} yawAt:{} pitchAt:{}", yaw,
                 pitch, bytes, yawOffs.empty() ? " -" : yawOffs, pitchOffs.empty() ? " -" : pitchOffs);

    if (probeYawSamples >= kProbeMaxSamples && probePitchSamples >= kProbeMaxSamples / 2) {
        probeDone = true;
        std::string yawSum, pitchSum;
        for (size_t i = 0; i < n; ++i) {
            if (probeYawSamples && probeYawHits[i] * 10 >= probeYawSamples * 8)
                yawSum += std::format(" 0x{:X}({}/{})", i * 4, probeYawHits[i], probeYawSamples);
            if (probePitchSamples && probePitchHits[i] * 10 >= probePitchSamples * 8)
                pitchSum += std::format(" 0x{:X}({}/{})", i * 4, probePitchHits[i], probePitchSamples);
        }
        Logger::Info("[AutoDisplacement] probe RESULT (offsets matching in >=80% of samples) yaw:{} pitch:{}",
                     yawSum.empty() ? " none" : yawSum, pitchSum.empty() ? " none" : pitchSum);
    }
}

void AutoDisplacement::onSendPacket(Event& evG) {
    auto& ev = reinterpret_cast<SendPacketEvent&>(evG);
    SDK::Packet* pkt = ev.getPacket();
    if (!pkt) return;

    const auto id = static_cast<uint8_t>(pkt->getID());
    if (id == kPacketPlayerAuthInput && applyMode() == ApplyMode::Packet) rewriteAuthInput(pkt);

    if (!std::get<BoolValue>(diagnostics).value) return;
    if (id != kPacketMovePlayer && id != kPacketInventoryTransaction && id != kPacketPlayerAuthInput) return;

    if (id == kPacketPlayerAuthInput && std::get<BoolValue>(packetProbe).value) probeAuthInput(pkt);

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
    float pktYaw = std::numeric_limits<float>::quiet_NaN();
    if (id == kPacketPlayerAuthInput && accessible(pkt, kAuthInputYawOffset + sizeof(float), false))
        std::memcpy(&pktYaw, reinterpret_cast<const char*>(pkt) + kAuthInputYawOffset, sizeof(float));

    Logger::Info("[AutoDisplacement] SEND {} t={}ms since_attack={:.0f}ms player_yaw={:.1f} pkt_yaw={:.1f} saved_yaw={:.1f}",
                 name, std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000000,
                 sinceAttack, yaw, pktYaw, savedYaw);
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

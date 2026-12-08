#pragma once

#include "client/feature/module/Module.h"
#include "util/LMath.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string_view>

namespace SDK {
    class Packet;
}

// Auto Displacement (v2)
//
// Private-test helper for servers whose custom addon derives knockback from the ATTACKER'S YAW.
//
//  1. Press the save key: the current camera yaw is stored (the direction hit players should be launched).
//  2. Hold the activation key and attack.
//  3. While the "window" is open, the yaw that the game derives for the PLAYER from the camera
//     (UpdatePlayerFromCameraSystemUtil::_updatePlayer, see UpdatePlayerCameraEvent) is replaced by the saved
//     yaw. The real camera angles are never modified, so when the window closes the player rotation simply
//     follows the camera again - there is nothing to "restore".
//
// Why a window and not a post-attack swap: the addon reads the attacker's rotation inside a system.run
// callback queued from a before-event, which runs later in the SAME server tick. The server therefore uses the
// last PlayerAuthInput it processed up to that tick boundary, which can predate the attack. The saved yaw has
// to be on the wire before the attack (lead) and for a few ticks after it (tail). See REVIEW.md.
class AutoDisplacement final : public Module {
public:
    AutoDisplacement();
    ~AutoDisplacement() override = default;

    void onEnable() override;
    void onDisable() override;

private:
    using Clock = std::chrono::steady_clock;

    enum class ApplyMode : int {
        WhileHeld = 0, // whole time the activation key is held (+ tail after release): guaranteed lead time
        OnAttack = 1,  // activation key + attack button (+ tail after each attack): lead only for follow-up hits
        Packet = 2,    // outgoing PLAYER_AUTH_INPUT yaw only, while the key is held (+ tail); aim/camera untouched
    };

    // --- events
    void onKeyUpdate(Event& evG);
    void onClick(Event& evG);
    void onAttack(Event& evG);
    void onCameraUpdate(Event& evG);
    void onFocusLost(Event& evG);
    void onLeaveGame(Event& evG);
    void onSendPacket(Event& evG);
    void onPacketReceive(Event& evG);

    // --- helpers
    [[nodiscard]] ApplyMode applyMode();
    [[nodiscard]] Clock::duration tailDuration();
    [[nodiscard]] static bool cursorGrabbed();
    [[nodiscard]] bool windowWanted(Clock::time_point now);
    void setActivation(bool down, Clock::time_point now);
    void extendWindow(Clock::time_point now);
    void saveDirection(Clock::time_point now);
    void resetInput();
    void restoreHead(float yaw);
    void probeAuthInput(SDK::Packet* pkt);
    void rewriteAuthInput(SDK::Packet* pkt);
    void trackHeadField(const char* raw, float pktYaw);
    void updatePacketHead(Clock::time_point now);
    void resetHeadField();
    [[nodiscard]] bool packetWindowOpen(Clock::time_point now);
    void resetProbe();
    template<typename... Args>
    void diag(std::string_view fmt, Args&&... args); // defined in the .cpp (only used there)

    // --- settings
    EnumData applyModeData;
    ValueType saveDirectionKey = KeyValue('X');
    ValueType activationKey = KeyValue('V');
    ValueType holdAfterMs = FloatValue(150.f);
    ValueType playersOnly = BoolValue(true);
    ValueType useCameraAngles = BoolValue(true);
    ValueType syncHead = BoolValue(true);
    ValueType notifyOnSave = BoolValue(true);
    ValueType diagnostics = BoolValue(false);
    ValueType packetProbe = BoolValue(false);
    ValueType packetMoveHead = BoolValue(false);

    // --- state (main thread only, except where noted)
    float savedYaw = 0.f;
    bool hasSavedYaw = false;

    bool activationHeld = false;
    bool saveKeyDown = false;
    bool attackButtonDown = false;

    Clock::time_point holdUntil {};   // end of the tail window
    bool overrideApplied = false;     // an override was applied in the most recent camera update
    bool headRestorePending = false;  // first non-override update seen, restore head on the next one

    Vec4 lastLookAngles {};           // raw camera quaternion from the latest camera update
    Clock::time_point lastLookTime {};
    bool haveLook = false;

    // --- diagnostics
    std::atomic<int64_t> lastAttackTicks { 0 }; // Clock ticks of the latest tracked attack (0 = none)
    std::atomic<uint64_t> lastAttackTarget { 0 };
    Clock::time_point lastCrosshairLog {};
    Clock::time_point overrideStart {};
    bool diagOffThreadWarned = false;

    // Packet probe (read-only): finds which 4-byte offsets of the outgoing PLAYER_AUTH_INPUT packet object
    // hold the local player's yaw / pitch. Main thread only.
    static constexpr size_t kProbeFloats = 128; // scans the first 0x200 bytes
    static constexpr int kProbeMaxSamples = 40;
    std::array<uint16_t, kProbeFloats> probeYawHits {};
    std::array<uint16_t, kProbeFloats> probePitchHits {};
    int probeYawSamples = 0;
    int probePitchSamples = 0;
    int probeSeen = 0;
    bool probeDone = false;

    // Packet-yaw rewrite state (main thread only)
    uint32_t rewriteCount = 0;
    uint32_t guardFailures = 0;
    bool rewriteOffThreadWarned = false;

    // Packet Yaw "Move Head": local head turned to the saved yaw while the packet window is open, and the
    // packet's head-yaw field rewritten once its offset has been verified at runtime (never assumed).
    bool packetHeadApplied = false;   // local head currently forced to savedYaw
    int headFieldStreak = 0;          // consecutive packets whose head field equalled the packet yaw
    float headFieldFirstYaw = 0.f;
    bool headFieldVaried = false;     // the matching yaw changed while matching (rules out a constant field)
    bool headFieldVerified = false;
    uint32_t headFieldSamples = 0;
    bool headFieldGaveUp = false;
};

#pragma once

#include "../../Module.h"
#include <chrono>
#include <cstdint>
#include <vector>

class HitFlick : public Module {
public:
    HitFlick();
    virtual ~HitFlick() = default;

    void onEnable() override;
    void onDisable() override;

private:
    // Where the view flicks to. Left, Right and Back are relative to the way you are facing (see util/FlickDirection.h);
    // Target Movement is the older behavior, following where the hit player moves.
    EnumData direction;
    ValueType flickAngle = FloatValue(90.f);        // How far Left and Right turn (degrees). Back always turns all the way around.
    ValueType flickDuration = FloatValue(140.f);
    ValueType hitWindow = FloatValue(900.f);        // How long after a swing a hurt packet still counts as that hit (ms).
    ValueType sampleDelay = FloatValue(0.f);        // Wait this long after the hurt packet before reading the target's movement (ms). 0 = read at once.
    ValueType returnSmoothing = FloatValue(0.f);    // Ease the camera back over the last part of the flick (ms). 0 = snap back.

    // Swings that are still waiting for the server's hurt animation. Only the runtime id is kept:
    // the Actor pointer can be freed (target leaves, dies, changes dimension) before the packet arrives.
    struct PendingHit {
        uint64_t runtimeId = 0;
        std::chrono::steady_clock::time_point time {};
    };
    std::vector<PendingHit> pendingHits;

    // A confirmed hit whose movement is read after sampleDelay.
    bool sampling = false;
    uint64_t samplingRuntimeId = 0;
    std::chrono::steady_clock::time_point sampleAt {};

    bool flickActive = false;
    float flickYaw = 0.f;
    float flickPitch = 0.f;
    std::chrono::steady_clock::time_point flickEnd {};

    void onAttack(Event& ev);
    void onPacketReceive(Event& ev);
    void onTick(Event& ev);
    void onCameraUpdate(Event& ev);
    void onLeaveGame(Event& ev);
    void clearState(bool restoreHead);

    bool startFlick(uint64_t runtimeId, std::chrono::steady_clock::time_point now);
};

#pragma once
#include "../../TextModule.h"
#include "client/event/events/RenderLevelEvent.h"
#include "client/event/events/AfterMoveEvent.h"

#include <chrono>
#include <cstdint>

// A read-only test for "knockback displacement" on servers where the knockback direction comes from the attacker's look
// direction (for example Blurry's Java PvP addon). It never moves your view. After each hit it shows:
//  - your yaw at the click, 50 ms later and 100 ms later (so you can see whether your flick was in time),
//  - which way the enemy actually moved after the hit, and how far, with the enemy's own walking taken out (the speed
//    they already had when you hit is subtracted),
//  - the angle between that and each of your yaws, and between that and the plain "you -> enemy" direction,
//  - which of them it matches best.
class KnockbackTest : public TextModule {
public:
    KnockbackTest();
    ~KnockbackTest() override = default;

    std::wstringstream text(bool isDefault, bool inEditor) override;

    void onAttack(Event& event);
    void onAfterMove(Event& event);
    void onRenderLevel(RenderLevelEvent& event);

private:
    using Clock = std::chrono::steady_clock;

    ValueType logToFile = BoolValue(true);
    ValueType readAfterMs = FloatValue(250.f); // How long after the hit the enemy's movement is read.
    ValueType onlySprint = BoolValue(true);    // Only measure sprint hits (the big knockback).

    bool sprintingNow = false;                 // Were you sprinting on the last tick.
    bool sprintHit = false;
    float prevVelX = 0.f, prevVelZ = 0.f;      // The enemy's own movement per tick when you hit.

    bool tracking = false;
    bool got50 = false;
    bool got100 = false;
    uint64_t targetId = 0;
    Clock::time_point hitTime {};
    float yawHit = 0.f, yaw50 = 0.f, yaw100 = 0.f;
    float posX = 0.f, posZ = 0.f;       // The enemy when you clicked.
    float towardEnemy = 0.f;            // Yaw of the straight line from you to the enemy when you clicked.

    std::wstring result;
};

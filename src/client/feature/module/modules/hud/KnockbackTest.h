#pragma once
#include "../../TextModule.h"
#include "client/event/events/RenderLevelEvent.h"

#include <chrono>
#include <cstdint>

// A read-only test for "knockback displacement" on servers where the knockback direction comes from the attacker's look
// direction (for example Blurry's Java PvP addon). It never moves your view. After each hit it shows:
//  - your yaw at the click, 50 ms later and 100 ms later (so you can see whether your flick was in time),
//  - which way the enemy actually moved over the next half second, and how far,
//  - the angle between that and each of your yaws, and between that and the plain "you -> enemy" direction,
//  - which of them it matches best.
class KnockbackTest : public TextModule {
public:
    KnockbackTest();
    ~KnockbackTest() override = default;

    std::wstringstream text(bool isDefault, bool inEditor) override;

    void onAttack(Event& event);
    void onRenderLevel(RenderLevelEvent& event);

private:
    using Clock = std::chrono::steady_clock;

    ValueType logToFile = BoolValue(true);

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

#pragma once
// Which way HitFlick turns the view. No game code in here, so it is unit tested on its own (tests/FlickDirectionTest.cpp).
//
// Yaw is in degrees, Bedrock style: yaw 0 faces +Z and a bigger yaw turns to the RIGHT (toward -X). So turning right by
// 90 degrees means yaw + 90, turning left means yaw - 90, and turning to face directly behind you means yaw + 180.

#include <cmath>

namespace FlickDirection {
    enum Mode : int {
        Left = 0,
        Right = 1,
        Back = 2,
        TargetMovement = 3, // Follows where the hit player is moving; not computed here (needs the player's motion).
    };

    // Keeps the yaw in (-180, 180].
    inline float wrap(float yaw) {
        return std::remainder(yaw, 360.f);
    }

    // The yaw to look at for the fixed directions. `angle` is how far to turn for Left and Right (in degrees, 0..180);
    // Back always turns the whole way around. Returns false for a mode that is not a fixed direction.
    inline bool fixedYaw(int mode, float facingYaw, float angle, float& outYaw) {
        switch (mode) {
        case Left:
            outYaw = wrap(facingYaw - angle);
            return true;
        case Right:
            outYaw = wrap(facingYaw + angle);
            return true;
        case Back:
            outYaw = wrap(facingYaw + 180.f);
            return true;
        default:
            return false;
        }
    }
}

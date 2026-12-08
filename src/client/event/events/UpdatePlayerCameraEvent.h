#pragma once
#include "client/event/Event.h"
#include "util/Crypto.h"
#include "util/LMath.h"

#include <cmath>
#include <optional>

// Dispatched by GenericHooks::hkUpdatePlayer around
// UpdatePlayerFromCameraSystemUtil::_updatePlayer, i.e. the function that copies the CAMERA's look angles
// (SDK::CameraComponent::lookAngles) into the PLAYER's rotation.
//
//  - setViewAngles(): the substitute angles used for that one call only. The hook puts the real lookAngles
//    back afterwards, so the camera keeps following the mouse while the player rotation (and whatever is
//    derived from it, e.g. what is sent to the server) uses the substitute. Last writer wins, so modules
//    that must beat others register with a LOWER priority (they run later).
//  - getCameraAngles(): the real camera orientation (x = pitch, y = yaw, degrees), decoded from the raw
//    quaternion on demand. Empty when the hook did not supply it.
class UpdatePlayerCameraEvent : public Event {
public:
    static const uint32_t hash = TOHASH(UpdatePlayerCameraEvent);

    UpdatePlayerCameraEvent() = default;
    explicit UpdatePlayerCameraEvent(Vec4 const& lookAngles)
        : rawLookAngles(lookAngles)
        , hasLookAngles(true) {}

    void setViewAngles(Vec2 const& angles) { newViewAngles = angles; }

    std::optional<Vec2> getNewRot() { return newViewAngles; }

    [[nodiscard]] std::optional<Vec4> getRawLookAngles() const {
        if (!hasLookAngles) return std::nullopt;
        return rawLookAngles;
    }

    [[nodiscard]] std::optional<Vec2> getCameraAngles() const {
        if (!hasLookAngles) return std::nullopt;
        return decodeLookAngles(rawLookAngles);
    }

    // Exact inverse of util::RotToQuaternion (roll = 0). RotToQuaternion stores, for half-angles
    // cx/sx (pitch) and cy/sy (yaw):  x = -sx*sy,  y = cx*cy,  z = sx*cy,  w = cx*sy.
    // The tangent half-angle identities below recover the full +-180 degree range of both angles and do not
    // need a unit quaternion. (util::QuaternionToRot is NOT this inverse and must not be used for this.)
    [[nodiscard]] static Vec2 decodeLookAngles(Vec4 const& q) {
        constexpr float radToDeg = 180.f / pi_f;
        const float pitch = std::remainder(2.f * std::atan2(q.z, q.y) * radToDeg, 360.f);
        const float yaw = std::remainder(2.f * std::atan2(q.w, q.y) * radToDeg, 360.f);
        return Vec2 { pitch, yaw };
    }

private:
    std::optional<Vec2> newViewAngles;
    Vec4 rawLookAngles {};
    bool hasLookAngles = false;
};

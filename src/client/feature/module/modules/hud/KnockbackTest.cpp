#include "pch.h"
#include "KnockbackTest.h"

#include "client/event/events/AttackEvent.h"
#include "mc/common/client/game/ClientInstance.h"
#include "mc/common/world/level/Level.h"

#include <cmath>

namespace {
constexpr float kRadToDeg = 57.29577951f;
constexpr int kReadAtMs = 500;     // How long after the hit the enemy's movement is read.
constexpr float kMinMove = 0.25f;  // Less than this is the enemy's own walking, not knockback.

// The yaw of a direction in Minecraft's convention (0 = +Z, a look direction is (-sin yaw, cos yaw)).
float yawOf(float dx, float dz) { return std::atan2(-dx, dz) * kRadToDeg; }

// How many degrees apart two yaws are, 0 to 180.
float apart(float a, float b) {
    float d = std::fmod(std::fabs(a - b), 360.f);
    return d > 180.f ? 360.f - d : d;
}

std::wstring deg(float v) {
    std::wostringstream s;
    s << std::fixed << std::setprecision(0) << v << L"°";
    return s.str();
}
} // namespace

KnockbackTest::KnockbackTest()
    : TextModule("KnockbackTest", LocalizeString::get("client.textmodule.knockbackTest.name"),
                 LocalizeString::get("client.textmodule.knockbackTest.desc"), HUD, 1400.f) {
    listen<AttackEvent>((EventListenerFunc)&KnockbackTest::onAttack);
    Eventing::get().listen<RenderLevelEvent, &KnockbackTest::onRenderLevel>(this);

    addSetting("logToFile", LocalizeString::get("client.textmodule.knockbackTest.logToFile.name"),
               LocalizeString::get("client.textmodule.knockbackTest.logToFile.desc"), logToFile);

    result = L"hit someone";
}

std::wstringstream KnockbackTest::text(bool isDefault, bool inEditor) {
    std::wstringstream out;
    if (isDefault || inEditor) {
        out << L"look 12° | +50ms 30° | +100ms 45° || moved 0.62 toward 40°";
        return out;
    }
    out << result;
    return out;
}

void KnockbackTest::onAttack(Event& evG) {
    auto& ev = reinterpret_cast<AttackEvent&>(evG);
    auto* ci = SDK::ClientInstance::get();
    auto* lp = ci ? ci->getLocalPlayer() : nullptr;
    auto* target = ev.getActor();
    if (!lp || !target) return;

    // A new hit restarts the measurement.
    tracking = true;
    got50 = got100 = false;
    targetId = target->getRuntimeID();
    hitTime = Clock::now();
    yawHit = lp->getRot().y;
    posX = target->getPos().x;
    posZ = target->getPos().z;
    towardEnemy = yawOf(posX - lp->getPos().x, posZ - lp->getPos().z);
    result = L"measuring...";
}

void KnockbackTest::onRenderLevel(RenderLevelEvent&) {
    if (!tracking) return;
    auto* ci = SDK::ClientInstance::get();
    auto* lp = ci ? ci->getLocalPlayer() : nullptr;
    auto* level = (ci && ci->minecraft) ? ci->minecraft->getLevel() : nullptr;
    if (!lp || !level) {
        tracking = false;
        return;
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - hitTime).count();
    if (!got50 && elapsed >= 50) {
        yaw50 = lp->getRot().y;
        got50 = true;
    }
    if (!got100 && elapsed >= 100) {
        yaw100 = lp->getRot().y;
        got100 = true;
    }
    if (elapsed < kReadAtMs) return;
    tracking = false;

    SDK::Actor* target = nullptr;
    for (SDK::Actor* actor : level->getRuntimeActorList()) {
        if (actor && actor->getRuntimeID() == targetId) {
            target = actor;
            break;
        }
    }
    if (!target) {
        result = L"the enemy is gone, try again";
        return;
    }

    const float dx = target->getPos().x - posX;
    const float dz = target->getPos().z - posZ;
    const float moved = std::sqrt(dx * dx + dz * dz);

    std::wostringstream out;
    out << L"look " << deg(yawHit) << L" | +50ms " << deg(yaw50) << L" | +100ms " << deg(yaw100);
    const bool viewStill = apart(yawHit, yaw50) < 5.f && apart(yawHit, yaw100) < 5.f;
    if (viewStill) out << L" (your view did not move)";

    if (moved < kMinMove) {
        out << L" || enemy moved only " << std::fixed << std::setprecision(2) << moved << L" blocks, too little to read";
    } else {
        const float dir = yawOf(dx, dz);
        const float dHit = apart(dir, yawHit), d50 = apart(dir, yaw50), d100 = apart(dir, yaw100);
        const float dPos = apart(dir, towardEnemy);
        out << L" || enemy moved " << std::fixed << std::setprecision(2) << moved << L" toward " << deg(dir)
            << L" | off: click " << deg(dHit) << L", +50ms " << deg(d50) << L", +100ms " << deg(d100) << L", you->enemy "
            << deg(dPos);

        // Which direction it matches best (only counted if it is a real match).
        struct Option { const wchar_t* name; float diff; };
        const Option options[] = {{L"your yaw at the click", dHit}, {L"your yaw +50ms", d50},
                                  {L"your yaw +100ms", d100}, {L"the you->enemy line", dPos}};
        const Option* best = &options[0];
        for (auto const& o : options) {
            if (o.diff < best->diff) best = &o;
        }
        if (best->diff <= 35.f) out << L" || closest: " << best->name;
        else out << L" || no direction matches";
    }

    result = out.str();
    if (std::get<BoolValue>(logToFile)) {
        std::string narrow;
        for (wchar_t c : result) narrow += c < 128 ? static_cast<char>(c) : 'o'; // The degree sign becomes an o.
        Logger::Info("[KnockbackTest] {}", narrow);
    }
}

#include "pch.h"
#include "DeathCoordinates.h"
#include "client/Latite.h"
#include "client/event/Eventing.h"
#include "client/event/events/LeaveGameEvent.h"
#include "client/event/events/TickEvent.h"
#include "mc/common/client/game/ClientInstance.h"
#include "mc/common/world/actor/Actor.h"
#include "mc/common/client/player/LocalPlayer.h"
#include "mc/common/world/level/Dimension.h"

#include <cmath>
#include <format>

DeathCoordinates::DeathCoordinates()
    : Module("DeathCoordinates", LocalizeString::get("client.module.deathCoordinates.name"),
             LocalizeString::get("client.module.deathCoordinates.desc"), GAME) {
    addSetting("showDimension", LocalizeString::get("client.module.deathCoordinates.showDimension.name"),
               LocalizeString::get("client.module.deathCoordinates.showDimension.desc"), showDimension);
    addSetting("repeatOnRespawn", LocalizeString::get("client.module.deathCoordinates.repeatOnRespawn.name"),
               LocalizeString::get("client.module.deathCoordinates.repeatOnRespawn.desc"), repeatOnRespawn);

    listen<TickEvent>(static_cast<EventListenerFunc>(&DeathCoordinates::onTick));
    listen<LeaveGameEvent>(static_cast<EventListenerFunc>(&DeathCoordinates::onLeaveGame));
}

void DeathCoordinates::onLeaveGame(Event&) {
    seenAlive = false;
    dead = false;
}

void DeathCoordinates::onTick(Event&) {
    auto* lp = SDK::ClientInstance::get()->getLocalPlayer();
    if (!lp) {
        seenAlive = false;
        dead = false;
        return;
    }
    const auto health = lp->getHealth();
    if (!health) return;

    if (*health > 0.f) {
        if (dead) {
            // Back from the dead: the chat is readable again, so show the spot once more.
            dead = false;
            if (std::get<BoolValue>(repeatOnRespawn)) print(deathSpot, true);
        }
        seenAlive = true;

        // The same numbers the game shows: the block you stand in. The position is at your eyes, 1.62 above your feet.
        const Vec3 pos = lp->getPos();
        lastAlive.x = static_cast<int>(std::floor(pos.x));
        lastAlive.y = static_cast<int>(std::floor(pos.y - 1.62f + 0.01f));
        lastAlive.z = static_cast<int>(std::floor(pos.z));
        lastAlive.dimension = lp->dimension ? lp->dimension->dimensionName : std::string {};
        return;
    }

    // Health is 0 or less: you died, once (and only after having been seen alive, so joining while dead does nothing).
    if (!dead && seenAlive) {
        dead = true;
        deathSpot = lastAlive;
        print(deathSpot, false);
    }
}

void DeathCoordinates::print(Spot const& spot, bool again) {
    std::string where = std::format("X: {}  Y: {}  Z: {}", spot.x, spot.y, spot.z);

    if (std::get<BoolValue>(showDimension) && !spot.dimension.empty()) {
        std::string dim = spot.dimension;
        if (dim == "TheEnd") dim = "The End";
        where += std::format("  ({})", dim);
    }

    const std::string line = std::format("\xC2\xA7""c[Death]\xC2\xA7r {} {}", again ? "Reminder, you died at" : "You died at", where);
    Latite::get().getClientMessageQueue().push(line);
}

#include "pch.h"
#include "util/Logger.h"
#include "Level.h"

void SDK::Level::playSoundEvent(std::string const& text, Vec3 const& pos, float vol, float pitch) {
    float unk[4] {};
    memory::callVirtual<void>(this, 0xBD, text, pos, vol, pitch, unk);
}

// The native method walks the level's actor list. When the game changes that list at the same moment (you die and respawn,
// or a lot of players load in or out) it can meet a broken link and read a null pointer: that was a crash report of the
// same spot in two different builds. The call is guarded so that case gives an empty list for that frame instead of a crash.
// Plain data only in here: __try can't be in a function that has objects with destructors.
static bool callRuntimeActorListGuarded(SDK::Level* level, std::vector<SDK::Actor*>& out) {
    __try {
        // The native method returns the vector by value through the hidden output buffer in RDX.
        memory::callVirtual<void, std::vector<SDK::Actor*>&>(level, 0x145, out);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::vector<SDK::Actor*> SDK::Level::getRuntimeActorList() {
    std::vector<Actor*> list;

    if (!callRuntimeActorListGuarded(this, list)) {
        list.clear();
        static int reported = 0;
        if (reported < 5) {
            ++reported;
            Logger::Warn("[Level] the game faulted while listing the actors (a respawn or a player loading in); skipped this frame instead of crashing");
        }
    }
    return list;
}

std::unordered_map<UUID, SDK::PlayerListEntry>* SDK::Level::getPlayerList() {
    return *reinterpret_cast<std::unordered_map<UUID, SDK::PlayerListEntry>**>(reinterpret_cast<uintptr_t>(this) +
                                                                               0x4E8);
}

SDK::HitResult* SDK::Level::getHitResult() {
    return memory::callVirtual<HitResult*>(this, 0x14F);
}

SDK::HitResult* SDK::Level::getLiquidHitResult() {
    return memory::callVirtual<HitResult*>(this, 0x150);
}

bool SDK::Level::isClientSide() {
    return memory::callVirtual<bool>(this, 0x13E);
}

const std::string& SDK::Level::getLevelName() {
    return levelData->levelName;
}

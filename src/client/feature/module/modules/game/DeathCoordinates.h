#pragma once
#include "../../Module.h"

// Prints your coordinates in chat when you die, so you can find your way back to your items later.
class DeathCoordinates : public Module {
public:
    DeathCoordinates();

    void onTick(Event& ev);
    void onLeaveGame(Event& ev);

private:
    ValueType showDimension = BoolValue(true);
    ValueType repeatOnRespawn = BoolValue(true); // Print the line again once you are back, when chat is readable.

    struct Spot {
        int x = 0, y = 0, z = 0;
        std::string dimension;
    };

    bool seenAlive = false; // Health was above 0 at some point since joining; a death can only follow that.
    bool dead = false;
    Spot lastAlive;         // Where you were on the last tick you were alive.
    Spot deathSpot;         // Where the death was, kept for the repeat after respawning.

    void print(Spot const& spot, bool again);
};

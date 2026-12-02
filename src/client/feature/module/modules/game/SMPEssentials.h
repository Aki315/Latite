#pragma once
#include "../../Module.h"

// Small quality-of-life settings, in the spirit of the Java "SMP Essentials" mod.
//
//  - Inventory Sneak: if you were sneaking (held or toggled) when a screen opened, you keep sneaking while it is open.
//
// No Pumpkin Blur, Clear Lava/Water/Fog and Obvious Powder Snow are done with a resource pack instead (they only replace
// textures and fog files), so they are not part of this module.
class SMPEssentials final : public Module {
public:
    SMPEssentials();
    ~SMPEssentials() override = default;

    void onAfterMove(Event& event);

private:
    ValueType inventorySneak = BoolValue(true);

    bool sneakBeforeScreen = false; // Were you sneaking on the last tick with no screen open?
};

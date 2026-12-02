#include "pch.h"
#include "SMPEssentials.h"

#include "client/event/events/AfterMoveEvent.h"
#include "mc/common/client/game/ClientInstance.h"
#include "mc/common/client/game/MinecraftGame.h"

SMPEssentials::SMPEssentials()
    : Module("SMPEssentials", LocalizeString::get("client.module.smpEssentials.name"),
             LocalizeString::get("client.module.smpEssentials.desc"), GAME) {
    addSetting("inventorySneak", LocalizeString::get("client.module.smpEssentials.inventorySneak.name"),
               LocalizeString::get("client.module.smpEssentials.inventorySneak.desc"), inventorySneak);

    // Lower priority than the default (0): runs after Toggle Sprint/Sneak has set its toggled sneak for this tick.
    listen<AfterMoveEvent>((EventListenerFunc)&SMPEssentials::onAfterMove, false, -10);
}

// Inventory Sneak. With a screen open the game stops your sneaking; this puts it back for as long as the screen is open,
// if you were sneaking when it opened. With no screen open it only remembers whether you are sneaking.
void SMPEssentials::onAfterMove(Event& evG) {
    auto& ev = reinterpret_cast<AfterMoveEvent&>(evG);
    auto* input = ev.getMoveInputHandler();
    auto* ci = SDK::ClientInstance::get();
    if (!input || !ci || !ci->minecraftGame) return;

    if (!std::get<BoolValue>(inventorySneak)) {
        sneakBeforeScreen = false;
        return;
    }

    const bool screenOpen = !ci->minecraftGame->isCursorGrabbed();
    if (!screenOpen) {
        sneakBeforeScreen = input->rawInputState.sneakDown || input->inputState.sneakDown || input->sneaking;
        return;
    }
    if (sneakBeforeScreen) {
        input->rawInputState.sneakDown = true;
        input->inputState.sneakDown = true;
        input->sneaking = true;
    }
}

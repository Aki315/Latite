#include "pch.h"
#include "SMPEssentials.h"

#include <util/DrawUtil3D.h>
#include "client/event/events/AfterMoveEvent.h"
#include "client/event/events/ClickEvent.h"
#include "client/event/events/PacketReceiveEvent.h"
#include "mc/common/client/game/ClientInstance.h"
#include "mc/common/client/game/MinecraftGame.h"
#include "mc/common/client/renderer/MaterialPtr.h"
#include "mc/common/network/Packet.h"
#include "mc/common/world/level/BlockSource.h"
#include "mc/common/world/level/block/Block.h"
#include "mc/common/world/level/block/BlockLegacy.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

namespace {
    // The search works for at most this long each frame (checked every few blocks), however big the range is.
    constexpr std::chrono::microseconds kScanBudget { 900 };
    constexpr size_t kTimeCheckEvery = 128;
    constexpr size_t kMaxOutlines = 400; // A big field of powder snow: only the nearest blocks get an outline.

    // Packets that mean a block (or a whole chunk) changed: UpdateBlock 21, LevelChunk 58, UpdateBlockSynced 110,
    // UpdateSubChunkBlocks 172. Any of them only asks for an early search, so a wrong id costs one extra search.
    bool isBlockChangePacket(uint8_t id) { return id == 21 || id == 58 || id == 110 || id == 172; }
} // namespace

SMPEssentials::SMPEssentials()
    : Module("SMPEssentials", LocalizeString::get("client.module.smpEssentials.name"),
             LocalizeString::get("client.module.smpEssentials.desc"), GAME) {
    addSetting("obviousPowderSnow", LocalizeString::get("client.module.smpEssentials.obviousPowderSnow.name"),
               LocalizeString::get("client.module.smpEssentials.obviousPowderSnow.desc"), obviousPowderSnow);
    addSetting("powderSnowColor", LocalizeString::get("client.module.smpEssentials.powderSnowColor.name"),
               LocalizeString::get("client.module.smpEssentials.powderSnowColor.desc"), powderSnowColor,
               "obviousPowderSnow"_istrue);
    addSliderSetting("powderSnowRange", LocalizeString::get("client.module.smpEssentials.powderSnowRange.name"),
                     LocalizeString::get("client.module.smpEssentials.powderSnowRange.desc"), powderSnowRange,
                     FloatValue(2.f), FloatValue(24.f), FloatValue(1.f), "obviousPowderSnow"_istrue);
    addSetting("inventorySneak", LocalizeString::get("client.module.smpEssentials.inventorySneak.name"),
               LocalizeString::get("client.module.smpEssentials.inventorySneak.desc"), inventorySneak);

    Eventing::get().listen<RenderLevelEvent, &SMPEssentials::onRenderLevel>(this);
    listen<PacketReceiveEvent>((EventListenerFunc)&SMPEssentials::onBlockChangePacket);
    listen<ClickEvent>((EventListenerFunc)&SMPEssentials::onClick);
    // Lower priority than the default (0): runs after Toggle Sprint/Sneak has set its toggled sneak for this tick.
    listen<AfterMoveEvent>((EventListenerFunc)&SMPEssentials::onAfterMove, false, -10);
}

void SMPEssentials::onBlockChangePacket(Event& evG) {
    auto& ev = reinterpret_cast<PacketReceiveEvent&>(evG);
    auto* pkt = ev.getPacket();
    if (pkt && isBlockChangePacket(static_cast<uint8_t>(pkt->getID()))) dirty = true;
}

// You place or break a block on your own screen before the server confirms it.
void SMPEssentials::onClick(Event& evG) {
    auto& ev = reinterpret_cast<ClickEvent&>(evG);
    if (ev.isDown() && ev.getClickType() != ClickEvent::ClickType::Wheel) dirty = true;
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

void SMPEssentials::startScan(int radius, BlockPos center) {
    scanning = true;
    scanRadius = radius;
    scanCenter = center;
    scanIndex = 0;
    building.clear();
}

// Looks at the next slice of the cube around scanCenter. The cube is walked as one long run of blocks, so the search
// can stop after any block and carry on next frame.
void SMPEssentials::stepScan() {
    auto* ci = SDK::ClientInstance::get();
    auto* region = ci ? ci->getRegion() : nullptr;
    if (!region) {
        scanning = false;
        return;
    }

    const size_t side = static_cast<size_t>(scanRadius) * 2 + 1;
    const size_t total = side * side * side;
    const auto deadline = std::chrono::steady_clock::now() + kScanBudget;
    size_t sinceCheck = 0;

    while (scanIndex < total) {
        if (++sinceCheck >= kTimeCheckEvery) {
            sinceCheck = 0;
            if (std::chrono::steady_clock::now() >= deadline) break;
        }
        const size_t index = scanIndex++;
        const int dx = static_cast<int>(index % side) - scanRadius;
        const int dy = static_cast<int>((index / side) % side) - scanRadius;
        const int dz = static_cast<int>(index / (side * side)) - scanRadius;

        const BlockPos bp { scanCenter.x + dx, scanCenter.y + dy, scanCenter.z + dz };
        SDK::Block* block = region->getBlock(bp);
        if (!block) continue;

        SDK::BlockLegacy* legacy = block->legacyBlock;
        if (!legacy) continue;

        auto cached = isSnowCache.find(legacy);
        if (cached == isSnowCache.end()) {
            cached = isSnowCache.emplace(legacy, legacy->namespacedId.getString() == "minecraft:powder_snow").first;
        }
        if (cached->second) building.push_back(bp);
    }

    if (scanIndex >= total) finishScan();
}

void SMPEssentials::finishScan() {
    auto distanceSq = [&](BlockPos const& bp) {
        const long long dx = bp.x - scanCenter.x, dy = bp.y - scanCenter.y, dz = bp.z - scanCenter.z;
        return dx * dx + dy * dy + dz * dz;
    };
    if (building.size() > kMaxOutlines) {
        std::nth_element(building.begin(), building.begin() + static_cast<std::ptrdiff_t>(kMaxOutlines), building.end(),
                         [&](BlockPos const& l, BlockPos const& r) { return distanceSq(l) < distanceSq(r); });
        building.resize(kMaxOutlines);
    }

    snow.swap(building);
    building.clear();
    hasScanned = true;
    lastRadius = scanRadius;
    lastCenter = scanCenter;
    lastScanDone = std::chrono::steady_clock::now();
    scanning = false;
}

void SMPEssentials::onRenderLevel(RenderLevelEvent& event) {
    auto* ci = SDK::ClientInstance::get();
    if (!ci || !ci->getLocalPlayer() || !ci->getRegion() || !std::get<BoolValue>(obviousPowderSnow)) {
        snow.clear();
        building.clear();
        hasScanned = false;
        scanning = false;
        return;
    }

    const int radius = static_cast<int>(std::get<FloatValue>(powderSnowRange).value);

    // Start a new search when none is running and it is time: you moved a block from where the last one was centered, the
    // range changed, a block changed, or a quarter of a second has passed. Searches are at least 50 ms apart.
    if (!scanning) {
        const Vec3 pos = ci->getLocalPlayer()->getPos();
        const BlockPos here { static_cast<int>(std::floor(pos.x)), static_cast<int>(std::floor(pos.y)),
                              static_cast<int>(std::floor(pos.z)) };
        const auto sinceDone = std::chrono::steady_clock::now() - lastScanDone;
        const bool movedAway = std::abs(here.x - lastCenter.x) >= 1 || std::abs(here.y - lastCenter.y) >= 1 ||
                               std::abs(here.z - lastCenter.z) >= 1;
        const bool early = sinceDone > std::chrono::milliseconds(50);
        if (!hasScanned || radius != lastRadius || ((movedAway || dirty) && early) ||
            sinceDone > std::chrono::milliseconds(250)) {
            dirty = false;
            startScan(radius, here);
        }
    }
    if (scanning) stepScan();

    if (snow.empty()) return;

    auto color = std::get<ColorValue>(powderSnowColor).getMainColor();
    auto dc = MCDrawUtil3D(ci->levelRenderer, SDK::ScreenContext::instance3d,
                           SDK::MaterialPtr::getSelectionBoxMaterial());
    constexpr float grow = 0.002f;
    for (BlockPos const& bp : snow) {
        AABB bb(Vec3(bp.x - grow, bp.y - grow, bp.z - grow),
                Vec3(bp.x + 1.f + grow, bp.y + 1.f + grow, bp.z + 1.f + grow));
        dc.drawBox(bb, color);
    }
    dc.flush();
}

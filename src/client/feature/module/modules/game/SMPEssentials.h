#pragma once
#include "../../Module.h"

#include <chrono>
#include <cstdint>
#include <unordered_map>
#include <vector>

// Small quality-of-life settings, in the spirit of the Java "SMP Essentials" mod.
//
//  - Obvious Powder Snow: outlines the powder snow blocks near you, so you can tell them from normal snow.
//  - Inventory Sneak: if you were sneaking (held or toggled) when a screen opened, you keep sneaking while it is open.
//
// Not done yet because they need game functions this client does not hook: No Pumpkin Blur, Clear Lava, Clear Water and
// Clear Fog.
class SMPEssentials final : public Module {
public:
    SMPEssentials();
    ~SMPEssentials() override = default;

    void onRenderLevel(RenderLevelEvent& event);
    void onAfterMove(Event& event);
    void onBlockChangePacket(Event& event);
    void onClick(Event& event);

private:
    ValueType obviousPowderSnow = BoolValue(true);
    ValueType powderSnowColor = ColorValue(0.3f, 0.85f, 1.f, 1.f);
    ValueType powderSnowRange = FloatValue(8.f);
    ValueType inventorySneak = BoolValue(true);

    // The powder snow search works a slice at a time (a time budget per frame), like the Cobweb Outline search, so a
    // large range never causes a stutter, and the result only replaces the old list when the whole search is done.
    void startScan(int radius, BlockPos center);
    void stepScan();
    void finishScan();

    std::vector<BlockPos> snow; // Powder snow of the last finished search, nearest first up to a limit.
    bool hasScanned = false;
    bool dirty = false; // A block changed (packet or click): search again soon.
    int lastRadius = 0;
    BlockPos lastCenter { 0, 0, 0 };
    std::chrono::steady_clock::time_point lastScanDone {};

    bool scanning = false;
    int scanRadius = 0;
    BlockPos scanCenter { 0, 0, 0 };
    size_t scanIndex = 0;
    std::vector<BlockPos> building;

    // Whether a block type is powder snow, so the name is only compared once per block type.
    std::unordered_map<const void*, bool> isSnowCache;

    bool sneakBeforeScreen = false; // Were you sneaking on the last tick with no screen open?
};

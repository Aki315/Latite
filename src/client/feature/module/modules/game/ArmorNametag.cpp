#include "pch.h"
#include "ArmorNametag.h"

#include "client/event/events/AttackEvent.h"
#include "client/event/events/RenderLayerEvent.h"
#include "client/event/events/UpdateEvent.h"
#include "mc/Addresses.h"
#include "mc/common/client/game/ClientInstance.h"
#include "mc/common/client/game/FontRepository.h"
#include "mc/common/client/gui/controls/UIControl.h"
#include "mc/common/client/gui/controls/VisualTree.h"
#include "util/DrawContext.h"
#include "util/WorldToScreen.h"
#include "mc/common/network/packet/ActorEventPacket.h"
#include "mc/common/network/Packet.h"
#include "mc/common/world/Minecraft.h"
#include "mc/common/entity/component/ActorEquipmentComponent.h"
#include "mc/common/world/Item.h"
#include "mc/common/world/ItemStack.h"
#include "mc/common/world/ItemStackBase.h"
#include "mc/common/world/actor/Actor.h"
#include "mc/common/world/level/Level.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {
using namespace ArmorNametagDetail;

enum class DisplayMode : int { Percentage = 0, Points = 1 };
enum class DurabilitySource : int { Actual = 0, Estimated = 1 };
enum class LabelStyle : int { Icons = 0, Letters = 1 };

// "\302\247" is the UTF-8 encoding of the section sign. Octal escapes stop after
// three digits, so a color code can follow directly without splitting the literal.
constexpr std::string_view kSectionSign = "\302\247";

// Everything this module appends begins with this marker ("\n§8[§7"). It is the
// single source of truth for both building and stripping the line.
constexpr std::string_view kArmorMarker = "\n\302\2478[\302\2477";

constexpr std::array<char, kSlotCount> kSlotLabels{'H', 'C', 'L', 'B'};
constexpr int kGreenAtOrAbove = 60;
constexpr int kYellowAtOrAbove = 25;

void addColor(std::string& text, char color) {
    text += kSectionSign;
    text += color;
}

// Reads what this client currently believes each armor slot holds.
ArmorSnapshot readArmor(SDK::Actor* actor) {
    ArmorSnapshot snapshot{};

    // Actor::getArmor() dereferences the equipment component internally, so guard it first.
    auto* equipment = actor->tryGetComponent<SDK::ActorEquipmentComponent>();
    if (!equipment || !equipment->armorContainer) return snapshot;

    for (int slot = 0; slot < kSlotCount; ++slot) {
        auto* stack = ArmorEstimate::safeGetArmor(actor, slot);
        if (!stack) continue;

        auto* item = stack->getItem();
        if (!item) continue; // Empty armor slot.

        const int maxDamage = item->getMaxDamage();
        if (maxDamage <= 0) continue; // Item has no durability value.

        const int damage = static_cast<int>(stack->getDamageValue());
        snapshot[slot] = ArmorDurability{std::clamp(maxDamage - damage, 0, maxDamage), maxDamage};
    }
    return snapshot;
}

std::string makeArmorLine(ArmorSnapshot const& armor, SlotLosses const& losses, DisplayMode mode) {
    std::string text(kArmorMarker);
    text.reserve(56);

    for (int slot = 0; slot < kSlotCount; ++slot) {
        if (slot != 0) text += ' ';

        const auto& durability = armor[slot];
        if (!durability) {
            addColor(text, '7');
            text += kSlotLabels[slot];
            text += "--";
            continue;
        }

        const int shown = std::clamp(durability->remaining - losses[slot], 0, durability->maxDamage);
        // Integer division rounds down, so a slightly damaged piece never reads "100%".
        const int percent = shown * 100 / durability->maxDamage;

        addColor(text, percent >= kGreenAtOrAbove ? 'a' : percent >= kYellowAtOrAbove ? 'e' : 'c');
        text += kSlotLabels[slot];
        if (losses[slot] > 0) text += '~'; // Only marked when the number is an estimate.
        if (mode == DisplayMode::Points) {
            text += std::to_string(shown);
        } else {
            text += std::to_string(percent);
            text += '%';
        }
    }

    addColor(text, '8');
    text += ']';
    return text;
}

// Runs fn(arg) and reports false if it hit a native access violation (a null or stale pointer inside the game). The Icons
// style reads other players' armor and draws it on the render thread, where the game can be changing the same players.
// Plain data only here: __try can't be in a function that has objects with destructors.
bool runGuarded(void (*fn)(void*), void* arg) {
    __try {
        fn(arg);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <typename F>
bool guarded(F&& f) {
    return runGuarded([](void* p) { (*static_cast<std::remove_reference_t<F>*>(p))(); }, &f);
}

d2d::Color percentColor(int percent) {
    if (percent >= kGreenAtOrAbove) return d2d::Color::RGB(85, 255, 85);
    if (percent >= kYellowAtOrAbove) return d2d::Color::RGB(255, 255, 85);
    return d2d::Color::RGB(255, 85, 85);
}

// The part of the shown number that is only a guess: the estimate minus what the server last synced, per slot.
SlotLosses estimatedLosses(ArmorEstimate::Trackers& trackers, SDK::Actor* actor, ArmorSnapshot const& armor) {
    SlotLosses losses{};
    if (auto const* tracker = trackers.find(actor->getRuntimeID())) {
        for (int slot = 0; slot < kSlotCount; ++slot) {
            const int guess = tracker->estimatedDamage(slot);
            if (guess < 0 || !armor[slot]) continue;
            const int serverDamage = armor[slot]->maxDamage - armor[slot]->remaining;
            losses[slot] = std::max(0, guess - serverDamage);
        }
    }
    return losses;
}

// Removes only this module's line, preserving other module-owned nametag lines.
std::string stripArmorLine(std::string_view tag) {
    const auto marker = tag.find(kArmorMarker);
    if (marker == std::string_view::npos) return std::string(tag);

    const auto nextLine = tag.find('\n', marker + kArmorMarker.size());
    std::string result(tag.substr(0, marker));
    if (nextLine != std::string_view::npos) result.append(tag.substr(nextLine));
    return result;
}

// These signatures are resolved by Latite at startup. Avoid calling SDK wrappers if one failed.
bool nameTagApiReady() {
    return Signatures::Actor_getNameTag.result && Signatures::Actor_setNameTag.result;
}

// Reads a float slider, tolerating a config that holds some other value type.
float getFloatOrDefault(ValueType const& value, float fallback) {
    if (!std::holds_alternative<FloatValue>(value)) return fallback;
    return std::get<FloatValue>(value).value;
}

auto* currentLevel() {
    auto* client = SDK::ClientInstance::get();
    return client && client->minecraft ? client->minecraft->getLevel() : nullptr;
}
} // namespace

ArmorNametag::ArmorNametag()
    : Module("ArmorNametag", LocalizeString::get("client.module.armorNametag.name"),
             LocalizeString::get("client.module.armorNametag.desc"), GAME) {
    durabilityDisplayMode.addEntry({static_cast<int>(DisplayMode::Percentage),
                                    LocalizeString::get("client.module.armorNametag.displayMode.percentage.name"),
                                    LocalizeString::get("client.module.armorNametag.displayMode.percentage.desc")});
    durabilityDisplayMode.addEntry({static_cast<int>(DisplayMode::Points),
                                    LocalizeString::get("client.module.armorNametag.displayMode.points.name"),
                                    LocalizeString::get("client.module.armorNametag.displayMode.points.desc")});
    addEnumSetting("displayMode", LocalizeString::get("client.module.armorNametag.displayMode.name"),
                   LocalizeString::get("client.module.armorNametag.displayMode.desc"), durabilityDisplayMode);

    slotLabelStyle.addEntry({static_cast<int>(LabelStyle::Icons),
                             LocalizeString::get("client.module.armorNametag.labelStyle.icons.name"),
                             LocalizeString::get("client.module.armorNametag.labelStyle.icons.desc")});
    slotLabelStyle.addEntry({static_cast<int>(LabelStyle::Letters),
                             LocalizeString::get("client.module.armorNametag.labelStyle.letters.name"),
                             LocalizeString::get("client.module.armorNametag.labelStyle.letters.desc")});
    addEnumSetting("labelStyle", LocalizeString::get("client.module.armorNametag.labelStyle.name"),
                   LocalizeString::get("client.module.armorNametag.labelStyle.desc"), slotLabelStyle);
    addSliderSetting("iconSize", LocalizeString::get("client.module.armorNametag.iconSize.name"),
                     LocalizeString::get("client.module.armorNametag.iconSize.desc"), iconSize, FloatValue(12.f),
                     FloatValue(64.f), FloatValue(1.f));
    addSliderSetting("iconTextSize", LocalizeString::get("client.module.armorNametag.iconTextSize.name"),
                     LocalizeString::get("client.module.armorNametag.iconTextSize.desc"), iconTextSize,
                     FloatValue(8.f), FloatValue(48.f), FloatValue(1.f));
    addSliderSetting("iconHeight", LocalizeString::get("client.module.armorNametag.iconHeight.name"),
                     LocalizeString::get("client.module.armorNametag.iconHeight.desc"), iconHeight, FloatValue(0.f),
                     FloatValue(2.5f), FloatValue(0.05f));
    addSetting("iconBackground", LocalizeString::get("client.module.armorNametag.iconBackground.name"),
               LocalizeString::get("client.module.armorNametag.iconBackground.desc"), iconBackground);

    durabilitySource.addEntry({static_cast<int>(DurabilitySource::Actual),
                               LocalizeString::get("client.module.armorNametag.durabilitySource.actual.name"),
                               LocalizeString::get("client.module.armorNametag.durabilitySource.actual.desc")});
    durabilitySource.addEntry({static_cast<int>(DurabilitySource::Estimated),
                               LocalizeString::get("client.module.armorNametag.durabilitySource.estimated.name"),
                               LocalizeString::get("client.module.armorNametag.durabilitySource.estimated.desc")});
    addEnumSetting("durabilitySource", LocalizeString::get("client.module.armorNametag.durabilitySource.name"),
                   LocalizeString::get("client.module.armorNametag.durabilitySource.desc"), durabilitySource);

    addSliderSetting("maxDistance", LocalizeString::get("client.module.armorNametag.maxDistance.name"),
                     LocalizeString::get("client.module.armorNametag.maxDistance.desc"), maxDistance,
                     FloatValue(0.f), FloatValue(128.f), FloatValue(1.f));

    addSliderSetting("weaponDamage", LocalizeString::get("client.module.armorNametag.weaponDamage.name"),
                     LocalizeString::get("client.module.armorNametag.weaponDamage.desc"), weaponDamage, FloatValue(1.f),
                     FloatValue(12.f), FloatValue(0.5f));
    addSetting("assumeSharpness", LocalizeString::get("client.module.armorNametag.assumeSharpness.name"),
               LocalizeString::get("client.module.armorNametag.assumeSharpness.desc"), assumeSharpness);
    addSliderSetting("strengthLevel", LocalizeString::get("client.module.armorNametag.strengthLevel.name"),
                     LocalizeString::get("client.module.armorNametag.strengthLevel.desc"), strengthLevel, FloatValue(0.f),
                     FloatValue(4.f), FloatValue(1.f));
    addSetting("assumeProtection", LocalizeString::get("client.module.armorNametag.assumeProtection.name"),
               LocalizeString::get("client.module.armorNametag.assumeProtection.desc"), assumeProtection);
    addSetting("assumeUnbreaking", LocalizeString::get("client.module.armorNametag.assumeUnbreaking.name"),
               LocalizeString::get("client.module.armorNametag.assumeUnbreaking.desc"), assumeUnbreaking);
    addSliderSetting("wearScale", LocalizeString::get("client.module.armorNametag.wearScale.name"),
                     LocalizeString::get("client.module.armorNametag.wearScale.desc"), wearScale, FloatValue(0.5f),
                     FloatValue(3.f), FloatValue(0.05f));
    addSetting("debugLog", LocalizeString::get("client.module.armorNametag.debugLog.name"),
               LocalizeString::get("client.module.armorNametag.debugLog.desc"), debugLog);

    listen<UpdateEvent>((EventListenerFunc)&ArmorNametag::onUpdate);
    listen<PacketReceiveEvent>((EventListenerFunc)&ArmorNametag::onPacketReceive);
    listen<AttackEvent>((EventListenerFunc)&ArmorNametag::onAttack);
    listen<RenderLayerEvent>((EventListenerFunc)&ArmorNametag::onRenderLayer);
}

void ArmorNametag::onPacketReceive(Event& evG) {
    auto& ev = reinterpret_cast<PacketReceiveEvent&>(evG);
    auto* pkt = ev.getPacket();
    if (!pkt) return;

    // When the server sends a player's whole armor again, the estimate for that player starts over from it. This
    // also handles re-equipping the same armor with the same durability (where comparing only the numeric damage
    // value is ambiguous).
    const uint64_t syncId = ArmorEstimate::syncArmorPacket(pkt);
    // Debug: shows whether the server resends a player's armor when it wears down, or only when it is put on or swapped.
    if (syncId != 0 && std::get<BoolValue>(debugLog)) Logger::Info("[ArmorNametag] server resent the armor of runtime id {}", syncId);
    if (syncId != 0 && static_cast<DurabilitySource>(durabilitySource.getSelectedKey()) == DurabilitySource::Estimated) trackers.noteArmorSync(syncId);
}

// Remember what you swung at them with, so the next health drop can be turned into armor wear.
void ArmorNametag::onAttack(Event& evG) {
    auto& ev = reinterpret_cast<AttackEvent&>(evG);
    auto* actor = ev.getActor();
    if (!actor || !actor->isPlayer()) return;

    auto* client = SDK::ClientInstance::get();
    trackers.noteOwnHit(actor->getRuntimeID(), ArmorEstimate::heldWeapon(client ? client->getLocalPlayer() : nullptr));
}

void ArmorNametag::onUpdate(Event&) {
    if (!nameTagApiReady() || !Signatures::ItemStackBase_getDamageValue.result) return;

    auto* client = SDK::ClientInstance::get();
    auto* level = currentLevel();
    auto* localPlayer = client ? client->getLocalPlayer() : nullptr;
    if (!level || !localPlayer) return;

    // Every player's tag is read, rebuilt and compared here: once per game tick is plenty, not once per frame.
    const auto frameNow = std::chrono::steady_clock::now();
    if (frameNow - lastUpdate < std::chrono::milliseconds(45)) return;
    lastUpdate = frameNow;

    const auto mode = static_cast<DisplayMode>(durabilityDisplayMode.getSelectedKey());
    const bool lettersStyle = static_cast<LabelStyle>(slotLabelStyle.getSelectedKey()) == LabelStyle::Letters;
    const bool estimating =
        static_cast<DurabilitySource>(durabilitySource.getSelectedKey()) == DurabilitySource::Estimated;
    const float maxDist = getFloatOrDefault(maxDistance, 32.f); // <= 0 means unlimited.
    const auto localPos = localPlayer->getPos();

    // What the estimate assumes about the armor, and the damage of a hit you did not throw.
    ArmorEstimate::Assumptions assume;
    assume.protection = std::get<BoolValue>(assumeProtection);
    assume.sharpness = std::get<BoolValue>(assumeSharpness);
    assume.unbreaking = std::get<BoolValue>(assumeUnbreaking);
    assume.strength = static_cast<int>(std::lround(getFloatOrDefault(strengthLevel, 0.f)));
    const float otherHitDamage = getFloatOrDefault(weaponDamage, 7.f) + (assume.sharpness ? 3.f : 0.f) +
                                 3.f * static_cast<float>(assume.strength);
    assume.wearScale = getFloatOrDefault(wearScale, 1.f);
    assume.debug = std::get<BoolValue>(debugLog);

    // Follow every player's armor, also the ones out of range of the nametag line.
    if (estimating) trackers.tick(level, localPlayer, assume, otherHitDamage);
    else trackers.forget();

    for (SDK::Actor* actor : level->getRuntimeActorList()) {
        if (!actor || actor == localPlayer || !actor->isPlayer()) continue;

        const std::string currentTag = actor->getNameTag();
        const std::string baseTag = stripArmorLine(currentTag);

        // Re-derive from the live tag every update, so legitimate name changes
        // from the server are picked up and our line is never stacked twice.
        std::string desiredTag(baseTag);

        // Don't turn a deliberately empty (hidden) nametag into a visible one,
        // don't leave a frozen readout on players who became invisible, and drop
        // the line once a player is farther away than the configured range.
        const bool inRange = maxDist <= 0.f || actor->getPos().distance(localPos) <= maxDist;
        // The Icons style is drawn on the screen instead (onRenderLayer), so the nametag line is left out (and an old
        // one is removed when the style was just switched).
        if (lettersStyle && !baseTag.empty() && !actor->isInvisible() && inRange) {
            const ArmorSnapshot armor = readArmor(actor);
            const SlotLosses losses = estimating ? estimatedLosses(trackers, actor, armor) : SlotLosses{};
            desiredTag += makeArmorLine(armor, losses, mode);
        }

        if (desiredTag != currentTag) {
            actor->setNameTag(&desiredTag);
        }
    }
}

// Icons style: for every player in range, their armor pieces drawn above their head with the durability beside each one.
// Items go through the game's own item drawing, like the Armor HUD, and the anchor is projected like Health Indicator.
void ArmorNametag::noteFault(const char* what) {
    // Skip the icons for a few seconds after a fault, instead of hitting the same bad pointer every frame.
    pausedUntil = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    if (++faultCount <= 5) Logger::Warn("[ArmorNametag] the game faulted while {} (caught, icons paused for 3 s; {} so far)", what, faultCount);
}

void ArmorNametag::onRenderLayer(Event& evG) {
    if (static_cast<LabelStyle>(slotLabelStyle.getSelectedKey()) != LabelStyle::Icons) return;
    if (std::chrono::steady_clock::now() < pausedUntil) return;

    auto& ev = reinterpret_cast<RenderLayerEvent&>(evG);
    SDK::ScreenView* view = ev.getScreenView();
    if (!view || !view->visualTree || !view->visualTree->rootControl || view->visualTree->rootControl->name != "hud_screen")
        return;

    auto* client = SDK::ClientInstance::get();
    auto* localPlayer = client ? client->getLocalPlayer() : nullptr;
    auto* level = currentLevel();
    if (!localPlayer || !level || !client->minecraft || !client->minecraft->timer || !client->minecraftGame ||
        !client->minecraftGame->getFontRepository() || !ev.getUIRenderContext())
        return;

    const auto mode = static_cast<DisplayMode>(durabilityDisplayMode.getSelectedKey());
    const bool estimating =
        static_cast<DurabilitySource>(durabilitySource.getSelectedKey()) == DurabilitySource::Estimated;
    const float maxDist = getFloatOrDefault(maxDistance, 32.f);
    const float baseIcon = std::clamp(getFloatOrDefault(iconSize, 26.f), 8.f, 96.f);
    const float baseText = std::clamp(getFloatOrDefault(iconTextSize, 18.f), 6.f, 64.f);
    const float height = getFloatOrDefault(iconHeight, 0.45f);
    const bool background = std::get<BoolValue>(iconBackground);
    const float alpha = client->minecraft->timer->alpha;
    const Vec3 camPos = localPlayer->getPos();
    const auto font = Renderer::FontSelection::PrimaryRegular;

    MCDrawUtil mc{ev.getUIRenderContext(), client->minecraftGame->getFontRepository()->getMinecraftFont()};
    mc.setImmediate(false);

    struct Piece {
        SDK::ItemStack* stack;
        std::wstring text;
        d2d::Color color;
    };
    struct Entry {
        Vec2 screen;
        float distance;
        std::vector<Piece> pieces;
    };
    std::vector<Entry> entries;

    for (SDK::Actor* actor : level->getRuntimeActorList()) {
        if (!actor || actor == localPlayer || !actor->isPlayer() || actor->isInvisible()) continue;
        // A deliberately hidden nametag stays hidden.
        if (stripArmorLine(actor->getNameTag()).empty()) continue;

        const Vec3 cur = actor->getPos();
        const Vec3 old = actor->getPosOld();
        const AABB bb = actor->getBoundingBox();
        const Vec3 head = {(bb.lower.x + bb.higher.x) * 0.5f + (std::lerp(old.x, cur.x, alpha) - cur.x),
                           bb.higher.y + (std::lerp(old.y, cur.y, alpha) - cur.y) + height,
                           (bb.lower.z + bb.higher.z) * 0.5f + (std::lerp(old.z, cur.z, alpha) - cur.z)};
        const float dx = head.x - camPos.x, dy = head.y - camPos.y, dz = head.z - camPos.z;
        const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (maxDist > 0.f && distance > maxDist) continue;

        // Only players that are on the screen get their armor read at all.
        auto screen = WorldToScreen::convert(head, true);
        if (!screen) continue;

        ArmorSnapshot armor{};
        SDK::ItemStack* stacks[kSlotCount] = {};
        const bool readOk = guarded([&] {
            armor = readArmor(actor);
            for (int slot = 0; slot < kSlotCount; ++slot) {
                if (armor[slot]) stacks[slot] = ArmorEstimate::safeGetArmor(actor, slot);
            }
        });
        if (!readOk) {
            noteFault("reading a player's armor");
            continue;
        }
        const SlotLosses losses = estimating ? estimatedLosses(trackers, actor, armor) : SlotLosses{};

        Entry entry{Vec2{}, distance, {}};
        // Helmet first, like the letters did.
        for (int slot = 0; slot < kSlotCount; ++slot) {
            if (!armor[slot]) continue;
            auto* stack = stacks[slot];
            if (!stack) continue;

            const int shown = std::clamp(armor[slot]->remaining - losses[slot], 0, armor[slot]->maxDamage);
            const int percent = shown * 100 / armor[slot]->maxDamage;
            std::wstring text = losses[slot] > 0 ? L"~" : L"";
            text += mode == DisplayMode::Points ? std::to_wstring(shown) : std::to_wstring(percent) + L"%";
            entry.pieces.push_back({stack, std::move(text), percentColor(percent)});
        }
        if (entry.pieces.empty()) continue;

        entry.screen = *screen;
        entries.push_back(std::move(entry));
    }
    if (entries.empty()) return;

    // Far to near, so closer players are drawn on top.
    std::sort(entries.begin(), entries.end(), [](Entry const& a, Entry const& b) { return a.distance > b.distance; });

    struct Placed {
        SDK::ItemStack* stack;
        Vec2 pos;
        float size;
    };
    std::vector<Placed> icons;

    // Backgrounds and texts first (not drawn yet), the items after them, and the texts last, so a text is above its icon.
    for (auto const& entry : entries) {
        const float scale = std::clamp(6.f / std::max(entry.distance, 1.f), 0.6f, 1.f);
        const float S = baseIcon * scale;
        const float ts = baseText * scale;
        const float gap = 3.f * scale;
        const float between = 8.f * scale;
        const float pad = 4.f * scale;

        std::vector<float> textWidth;
        float total = pad * 2.f;
        for (size_t i = 0; i < entry.pieces.size(); ++i) {
            const float tw = mc.getTextSize(entry.pieces[i].text, font, ts).x;
            textWidth.push_back(tw);
            total += S + gap + tw + (i + 1 < entry.pieces.size() ? between : 0.f);
        }

        const float left = entry.screen.x - total * 0.5f;
        const float top = entry.screen.y - S * 0.5f;
        if (background) {
            mc.fillRoundedRectangle(d2d::Rect(left, top - pad, left + total, top + S + pad), d2d::Color(0.f, 0.f, 0.f, 0.4f),
                                    S * 0.25f);
        }

        float x = left + pad;
        for (size_t i = 0; i < entry.pieces.size(); ++i) {
            icons.push_back({entry.pieces[i].stack, Vec2{x, top}, S});
            x += S + gap;
            mc.drawText(d2d::Rect(x, top, x + textWidth[i] + 2.f, top + S), entry.pieces[i].text, entry.pieces[i].color, font,
                        ts, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            x += textWidth[i] + between;
        }
    }

    mc.flush(false);
    // The size is the icon width in the units of the position, divided by 48 (same as Vault Predictor and WAILA).
    for (auto const& icon : icons) {
        const bool drawn = guarded([&] {
            // An empty slot or a stack whose item is gone would crash the game's item drawing.
            if (!icon.stack || !icon.stack->getItem()) return;
            mc.drawItem(icon.stack, icon.pos, icon.size / 48.f, 1.f);
        });
        if (!drawn) {
            noteFault("drawing an armor icon");
            break;
        }
    }
    mc.flush();
}

void ArmorNametag::onDisable() {
    trackers.forget();

    auto* level = currentLevel();
    if (!level || !nameTagApiReady()) return;

    for (SDK::Actor* actor : level->getRuntimeActorList()) {
        if (!actor || !actor->isPlayer()) continue;

        const std::string currentTag = actor->getNameTag();
        const std::string baseTag = stripArmorLine(currentTag);
        if (baseTag.size() == currentTag.size()) continue; // Not ours / nothing to remove.

        std::string restoredTag(baseTag);
        actor->setNameTag(&restoredTag);
    }
}

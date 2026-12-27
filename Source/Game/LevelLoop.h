#pragma once

#include "Game/Coop.h"
#include "Game/Engine.h"
#include "Game/Menu.h"
#include "Game/MenuFlow.h"
#include "Game/Panel.h"
#include "Game/Session.h"
#include "Game/Settings.h"
#include "Pg/ResourceArchive.h"
#include "Render/Renderer.h"

#include <GLFW/glfw3.h>

#include <array>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Command-line cheats, which the original does not have (its own are typed codes): each holds for the whole game and none touches a demo.
struct FCheats
{
    bool bGodMode = false;
    bool bInfiniteAmmo = false;
    bool bAllWeapons = false;
    bool bInfiniteMoney = false;
    // A development aid rather than a cheat: a second ship that follows the player, for trying the co-op paths.
    bool bCoopDummy = false;
};

// The campaign in LEVEL-ID order (tower.floor), which the lifts follow. CAVE\T3C2 has no LEVEL-ID; T3C1's lift leads to it, so it is 3.5.
// CAVE\T2C3 (2.5) is the one level no lift leads to.
inline constexpr std::array<std::pair<std::string_view, std::string_view>, 24> CampaignLevels = { {
    { "1.1", "underground\\t1u1" },
    { "1.2", "cave\\t1c1" },
    { "1.3", "cave\\t1c2" },
    { "1.4", "hitek\\t1h1" },
    { "1.5", "hitek\\t1h2" },
    { "2.1", "underground\\t2u1" },
    { "2.2", "underground\\t2u2" },
    { "2.3", "cave\\t2c1" },
    { "2.4", "cave\\t2c2" },
    { "2.5", "cave\\t2c3" },
    { "2.6", "hitek\\t2h1" },
    { "2.7", "hitek\\t2h2" },
    { "2.8", "cpu\\t2p1" },
    { "3.1", "underground\\t3u1" },
    { "3.2", "underground\\t3u2" },
    { "3.3", "underground\\t3u3" },
    { "3.4", "cave\\t3c1" },
    { "3.5", "cave\\t3c2" },
    { "3.6", "cave\\t3c3" },
    { "3.7", "hitek\\t3h1" },
    { "3.8", "hitek\\t3h2" },
    { "3.9", "hitek\\t3h3" },
    { "3.10", "cpu\\t3p1" },
    { "3.11", "cpu\\t3p2" },
} };

bool FCheats::* CheatFlag(std::string_view Argument);
std::optional<std::string> LevelArgument(std::string_view Text);
void ApplyCheats(const FCheats& Cheats, FPlayerInventory& Inventory);
std::optional<std::string> WaitForCoopLevel(GLFWwindow* Window, FRenderer& Renderer, FCoopLink& Coop);

std::expected<FLevelEnd, std::string> RunLevel(GLFWwindow* Window, FRenderer& Renderer, FResourceArchive& Archive, const std::string& LevelPath,
    std::optional<std::pair<float, float>> Start, const FCheats& Cheats, std::optional<FCarriedPlayer>& Carried, std::span<const std::string> DebugLevels,
    FPanel* Panel, const FMenuArt* MenuArt, std::optional<FSession>& Session, const FSession* Restore, FSettings& Settings,
    const std::vector<FDemoRecord>* Demo, bool bShowPage, FCoopLink* Coop);

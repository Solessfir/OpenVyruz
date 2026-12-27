#pragma once

#include "Game/Engine.h"
#include "Game/Menu.h"
#include "Game/Session.h"
#include "Game/Settings.h"
#include "Pg/ResourceArchive.h"
#include "Render/Renderer.h"

#include <GLFW/glfw3.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

struct FMenuSheets
{
    FSpriteSheet Menu;
    FSpriteSheet VMenu;
};

enum class EMenuChoice : uint8_t
{
    NewGame,
    // Restart Level and Load Game: the session in Chosen.
    Session,
    // Extras' Demo, or 30 seconds of an untouched main menu.
    Demo,
    Quit,
};

// How a level ends: through a lift to NextLevel, back to its start, to the main menu, or with the window closed.
enum class ELevelEnd : uint8_t
{
    Lift,
    Restart,
    Menu,
    Quit,
};

struct FLevelEnd
{
    ELevelEnd Kind = ELevelEnd::Quit;
    std::string NextLevel;
};

FMenuSheets CreateMenuSheets(FRenderer& Renderer, const FMenuArt& Art);

EMenuChoice RunMainMenu(GLFWwindow* Window, FRenderer& Renderer, FResourceArchive& Archive, const FMenuArt& Art, std::optional<FSession>& Session,
    FSettings& Settings, const std::filesystem::path& DataFolder, FSession& Chosen);

void FadeMenuBackdrop(GLFWwindow* Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, bool bGammaFx, bool bSound);

std::optional<ELevelEnd> RunGameMenu(GLFWwindow* Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings);

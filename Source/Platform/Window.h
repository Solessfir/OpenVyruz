#pragma once

#include "Game/Audio.h"
#include "Game/Panel.h"
#include "Pg/Gaf.h"
#include "Render/Renderer.h"

#include <GLFW/glfw3.h>

#include <cstdint>
#include <filesystem>
#include <utility>
#include <vector>

// The game's sound, which the menus and the level loop reach as the original reaches its globals; null while it has no output.
extern FAudio* GameAudio;
// The game folder, where the original keeps vz.sco, vzconf.txt and the session folders.
extern std::filesystem::path GameFolder;

// The window's place and size while windowed, kept across a fullscreen spell.
struct FWindowedPlace
{
    int X = 0;
    int Y = 0;
    int Width = int(ScreenWidth) * 2;
    int Height = int(ScreenHeight) * 2;
};

extern FWindowedPlace WindowedPlace;

// The window's letterbox scale and the screen's top left in it.
struct FLetterbox
{
    double Scale = 1.0;
    double Left = 0.0;
    double Top = 0.0;
};

// A key or mouse button going down, as WaitForInput (00404910) and FUN_00401880 wait for one.
class FInputPress
{
public:
    explicit FInputPress(GLFWwindow* Window);
    bool Poll();

private:
    std::vector<bool> Read() const;

    GLFWwindow* Window;
    std::vector<bool> Previous;
};

ESpriteBlend FrameBlend(const Gaf::FAnimationFrame& Frame);
void DrawHudSprite(FRenderer& Renderer, const FSpriteSheet& Sheet, const FHudSprite& Hud);

void CaptureCursor(GLFWwindow* Window);
uint32_t ClockMilliseconds();
void SetFullscreen(GLFWwindow* Window, bool bFullscreen);
bool IsAltDown(GLFWwindow* Window);
void StepFullscreenKey(GLFWwindow* Window);
void PollEvents(GLFWwindow* Window);
uint32_t DisplayFramePeriod();
FLetterbox WindowLetterbox(GLFWwindow* Window);
std::pair<int32_t, int32_t> ScreenCursor(GLFWwindow* Window);
void SetScreenCursor(GLFWwindow* Window, int32_t X, int32_t Y);

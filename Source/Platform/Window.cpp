#include "Platform/Window.h"

#include "Game/Input.h"
#include "Game/Loop.h"
#include "Game/Verify.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>

FAudio* GameAudio = nullptr;
std::filesystem::path GameFolder;
FWindowedPlace WindowedPlace;
bool bNetworkAwake = false;
std::function<bool()> WorldUnderMenu;
bool bWorldEndedUnderMenu = false;

namespace
{
// The original took the mouse for itself through DirectInput, so the system cursor never showed and never left the game; it draws its own where it wants one.
// The port keeps the cursor inside a fullscreen window, so it cannot wander to a second monitor, but lets it leave a window (GLFW lets go while either is unfocused); it hides it with a blank image.
GLFWcursor* BlankCursor = nullptr;
// Windows can drop the confinement on some focus changes, so it is applied again whenever the game becomes active.
bool bCursorToCapture = true;
bool bFullscreenKeyDown = false;

// The monitor holding the window's centre, else the primary one.
GLFWmonitor* WindowMonitor(GLFWwindow* const Window)
{
    int Count = 0;
    GLFWmonitor** const Monitors = glfwGetMonitors(&Count);
    int X = 0;
    int Y = 0;
    int Width = 0;
    int Height = 0;
    glfwGetWindowPos(Window, &X, &Y);
    glfwGetWindowSize(Window, &Width, &Height);
    for (GLFWmonitor* const Monitor : std::span(Monitors, size_t(std::max(Count, 0))))
    {
        int Left = 0;
        int Top = 0;
        const GLFWvidmode* const Mode = glfwGetVideoMode(Monitor);
        glfwGetMonitorPos(Monitor, &Left, &Top);
        const int CentreX = X + Width / 2;
        const int CentreY = Y + Height / 2;
        if (Mode && CentreX >= Left && CentreX < Left + Mode->width && CentreY >= Top && CentreY < Top + Mode->height)
        {
            return Monitor;
        }
    }

    return glfwGetPrimaryMonitor();
}
}

ESpriteBlend FrameBlend(const Gaf::FAnimationFrame& Frame)
{
    const uint32_t DrawMode = Frame.DrawFlags & AnimationBlendMask;
    return DrawMode == AdditiveDrawMode ? ESpriteBlend::Additive : DrawMode == InverseSourceDrawMode ? ESpriteBlend::InverseSourceColor : ESpriteBlend::Opaque;
}

void DrawHudSprite(FRenderer& Renderer, const FSpriteSheet& Sheet, const FHudSprite& Hud)
{
    const Gaf::FAnimationFrame& Frame = Hud.Frame;
    if (Frame.BitmapIndex != 0)
    {
        // A stretched frame's hotspot offset is scaled and truncated like the original's __ftol.
        const float OffsetX = Hud.ScaleX != 1.f ? std::trunc(float(Frame.OffsetX) * Hud.ScaleX) : float(Frame.OffsetX);
        const float OffsetY = Hud.ScaleY != 1.f ? std::trunc(float(Frame.OffsetY) * Hud.ScaleY) : float(Frame.OffsetY);
        Renderer.DrawSprite(Sheet, Frame.BitmapIndex - 1, Hud.X + OffsetX, Hud.Y + OffsetY, Frame.bMirrorX, Frame.bMirrorY,
            Hud.Alpha < 1.f ? ESpriteBlend::Alpha : FrameBlend(Frame), Hud.ScaleX, Hud.ScaleY, Hud.VisibleColumns, Hud.Diffuse, Hud.Specular, Hud.Alpha);
    }
}

void CaptureCursor(GLFWwindow* const Window)
{
    if (!BlankCursor)
    {
        static std::array<unsigned char, 4> Pixel{};
        const GLFWimage Image{ .width = 1, .height = 1, .pixels = Pixel.data() };
        BlankCursor = glfwCreateCursor(&Image, 0, 0);
    }

    glfwSetInputMode(Window, GLFW_CURSOR, GLFW_CURSOR_NORMAL);
    if (glfwGetWindowMonitor(Window))
    {
        glfwSetInputMode(Window, GLFW_CURSOR, GLFW_CURSOR_CAPTURED);
    }

    glfwSetCursor(Window, BlankCursor);
    bCursorToCapture = false;
}

uint32_t ClockMilliseconds()
{
    return uint32_t(ClockNowMilliseconds());
}

void SetFullscreen(GLFWwindow* const Window, const bool bFullscreen)
{
    if ((glfwGetWindowMonitor(Window) != nullptr) == bFullscreen)
    {
        return;
    }

    if (bFullscreen)
    {
        GLFWmonitor* const Monitor = WindowMonitor(Window);
        const GLFWvidmode* const Mode = Monitor ? glfwGetVideoMode(Monitor) : nullptr;
        if (!Mode)
        {
            return;
        }

        // Wayland gives no window position; the window then comes back wherever the compositor puts it.
        if (glfwGetPlatform() != GLFW_PLATFORM_WAYLAND)
        {
            glfwGetWindowPos(Window, &WindowedPlace.X, &WindowedPlace.Y);
        }

        glfwGetWindowSize(Window, &WindowedPlace.Width, &WindowedPlace.Height);
        glfwSetWindowMonitor(Window, Monitor, 0, 0, Mode->width, Mode->height, Mode->refreshRate);
    }
    else
    {
        glfwSetWindowMonitor(Window, nullptr, WindowedPlace.X, WindowedPlace.Y, WindowedPlace.Width, WindowedPlace.Height, GLFW_DONT_CARE);
    }

    bCursorToCapture = true;
}

bool IsAltDown(GLFWwindow* const Window)
{
    return glfwGetKey(Window, GLFW_KEY_LEFT_ALT) == GLFW_PRESS || glfwGetKey(Window, GLFW_KEY_RIGHT_ALT) == GLFW_PRESS;
}

// Alt+Enter or F11 switches between fullscreen and a window, wherever the game is.
void StepFullscreenKey(GLFWwindow* const Window)
{
    const bool bDown = glfwGetKey(Window, GLFW_KEY_F11) == GLFW_PRESS ||
        (IsAltDown(Window) && (glfwGetKey(Window, GLFW_KEY_ENTER) == GLFW_PRESS || glfwGetKey(Window, GLFW_KEY_KP_ENTER) == GLFW_PRESS));
    if (bDown && !bFullscreenKeyDown)
    {
        SetFullscreen(Window, glfwGetWindowMonitor(Window) == nullptr);
    }

    bFullscreenKeyDown = bDown;
}

// PgPoll's message pump (004813c0): once the window procedure has found the game inactive (AppActivate at 004814c0) and paused the clock (PgClockPause at 00469730), it blocks in GetMessage until the game is active again, so nothing moves meanwhile.
// Minimized or without the focus counts as inactive; on Wayland a window on a hidden workspace loses the focus, so nothing is drawn or presented for it.
void PollEvents(GLFWwindow* const Window)
{
    glfwPollEvents();
    if (WorldUnderMenu && !bWorldEndedUnderMenu)
    {
        bWorldEndedUnderMenu = WorldUnderMenu();
    }

    StepFullscreenKey(Window);
    StepMouseWheel();
    StepGamepad(ClockMilliseconds());
    // A Wayland window is mapped, and can take the focus, only after its first presented frame, so it is never inactive before its first focus.
    static bool bFocusedOnce = false;
    bFocusedOnce = bFocusedOnce || glfwGetWindowAttrib(Window, GLFW_FOCUSED) != 0;
    const auto IsInactive = [Window]
    {
        return !glfwWindowShouldClose(Window)
            && (glfwGetWindowAttrib(Window, GLFW_ICONIFIED) != 0 || (bFocusedOnce && glfwGetWindowAttrib(Window, GLFW_FOCUSED) == 0));
    };

    // A network game goes on out of focus, but silent, as an inactive game is.
    static bool bNetworkMuted = false;
    if (bNetworkAwake && IsInactive())
    {
        bCursorToCapture = true;
        if (GameAudio && !bNetworkMuted)
        {
            GameAudio->SetPaused(true);
        }

        bNetworkMuted = true;
        return;
    }

    if (bNetworkMuted && GameAudio)
    {
        GameAudio->SetPaused(false);
    }

    bNetworkMuted = false;
    if (!IsInactive())
    {
        if (bCursorToCapture)
        {
            CaptureCursor(Window);
        }

        return;
    }

    bCursorToCapture = true;

    PauseClock(true);
    if (GameAudio)
    {
        GameAudio->SetPaused(true);
    }

    while (IsInactive())
    {
        glfwWaitEvents();
    }

    if (GameAudio)
    {
        GameAudio->SetPaused(false);
    }

    PauseClock(false);
}

FInputPress::FInputPress(GLFWwindow* const Window) : Window(Window), Previous(Read())
{
}

bool FInputPress::Poll()
{
    const std::vector<bool> Now = Read();
    bool bPressed = false;
    for (size_t Index = 0; Index < Now.size(); ++Index)
    {
        bPressed = bPressed || (Now[Index] && !Previous[Index]);
    }

    Previous = Now;
    return bPressed;
}

std::vector<bool> FInputPress::Read() const
{
    std::vector<bool> Down;
    for (int Key = GLFW_KEY_SPACE; Key <= GLFW_KEY_LAST; ++Key)
    {
        Down.push_back(glfwGetKey(Window, Key) == GLFW_PRESS);
    }

    Down.push_back(glfwGetMouseButton(Window, GLFW_MOUSE_BUTTON_LEFT) == GLFW_PRESS);
    Down.push_back(glfwGetMouseButton(Window, GLFW_MOUSE_BUTTON_RIGHT) == GLFW_PRESS);
    Down.push_back(IsGamepadConfirmDown());
    return Down;
}

uint32_t DisplayFramePeriod()
{
    GLFWmonitor* const Monitor = glfwGetPrimaryMonitor();
    const GLFWvidmode* const DisplayMode = Monitor ? glfwGetVideoMode(Monitor) : nullptr;
    constexpr uint32_t FallbackRefreshHz = 60;
    const uint32_t RefreshHz = DisplayMode && DisplayMode->refreshRate > 0 ? uint32_t(DisplayMode->refreshRate) : FallbackRefreshHz;
    return std::max(1u, FramePeriodMilliseconds(RefreshHz * MillihertzPerHertz));
}

FLetterbox WindowLetterbox(GLFWwindow* const Window, const float ViewWidth)
{
    int Width = 0;
    int Height = 0;
    glfwGetWindowSize(Window, &Width, &Height);
    const double Scale = std::min(Width / double(ViewWidth), Height / double(ScreenHeight));
    return Scale <= 0.0 ? FLetterbox{} : FLetterbox{ .Scale = Scale, .Left = (Width - ViewWidth * Scale) / 2, .Top = (Height - ScreenHeight * Scale) / 2 };
}

// The mouse in the 640x480 screen, or the level's wide view, kept inside it as FUN_00451950 keeps the cursor.
std::pair<int32_t, int32_t> ScreenCursor(GLFWwindow* const Window, const float ViewWidth)
{
    const FLetterbox Box = WindowLetterbox(Window, ViewWidth);
    double X = 0.0;
    double Y = 0.0;
    glfwGetCursorPos(Window, &X, &Y);
    return {
        std::clamp(int32_t(std::floor((X - Box.Left) / Box.Scale)), 0, int32_t(ViewWidth) - 1),
        std::clamp(int32_t(std::floor((Y - Box.Top) / Box.Scale)), 0, int32_t(ScreenHeight) - 1),
    };
}

void SetScreenCursor(GLFWwindow* const Window, const int32_t X, const int32_t Y)
{
    constexpr double PixelCentre = 0.5;
    const FLetterbox Box = WindowLetterbox(Window, ScreenWidth);
    glfwSetCursorPos(Window, Box.Left + (X + PixelCentre) * Box.Scale, Box.Top + (Y + PixelCentre) * Box.Scale);
}

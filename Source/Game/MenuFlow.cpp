#include "Game/MenuFlow.h"

#include "Game/Audio.h"
#include "Game/Extras.h"
#include "Game/Input.h"
#include "Game/Language.h"
#include "Game/Loop.h"
#include "Pg/Gaf.h"
#include "Pg/Sound.h"
#include "Platform/Window.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <format>
#include <functional>
#include <ranges>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
// MenuCreate at 004209b0's rectangle for the menus: from 270, 90 to the screen's bottom right, items 45 pixels apart.
constexpr int32_t MenuLeft = 270;
constexpr int32_t MenuTop = 90;
constexpr int32_t MenuStepY = 45;

// The original's menus hold six rows at most, 45 apart, inside the frame drawn on their backdrop; one of the port's with more closes its rows up to end where the sixth would.
constexpr int32_t MenuStepFor(const size_t Rows)
{
    constexpr size_t FrameRows = 6;
    return Rows <= FrameRows ? MenuStepY : MenuStepY * int32_t(FrameRows - 1) / int32_t(Rows - 1);
}

// DifficultyName at 00403310 and the help texts at 0050d3e8.
constexpr std::array<std::string_view, DifficultyLevelCount> DifficultyNames{ "Easy", "Normal", "Hard", "Insane" };
constexpr std::array<std::string_view, DifficultyLevelCount> DifficultyHelps{ "For Beginners Only !!!", "A taste of Hell.", "Hurt me !", "Control Alt Del" };

constexpr uint32_t MillisecondsPerHour = 3600000;
constexpr uint32_t MillisecondsPerMinute = 60000;

// The characters typed since the editor last looked, from GLFW's character callback.
std::string TypedCharacters;

// RunMenu at 00421050: steps and draws a menu until an item is chosen, or nullopt when the window closes.
// The original keeps where a menu's last run left the cursor (menu +0x20) to start it there again; the port starts at the pointer.
// OnStep runs after each step and OnDraw after each frame's menu, as the menu's own function (menu +0x6c) does in both passes of MenuStep.
std::optional<size_t> RunMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, const FMenu& Menu, FRandom& Random,
    std::optional<std::pair<int32_t, int32_t>>& Cursor, const std::function<void(const FMenuState&)>& OnStep = {},
    const std::function<void(const FMenuState&)>& OnDraw = {})
{
    // RunMenu gives the gamma ramp the user's gamma back.
    Renderer.ResetGamma();
    FMenuState State = Art.Start(Menu);
    // RunMenu moves the mouse to the starting item; the port leaves the pointer where it is, and only the arrow keys move it to an item.
    // After the pad, the menu starts on its start item instead, highlighted.
    if (IsGamepadLastUsed())
    {
        FMenuArt::FocusStartItem(Menu, State);
        SetScreenCursor(Window, State.CursorX, State.CursorY);
    }
    else
    {
        std::tie(State.CursorX, State.CursorY) = ScreenCursor(Window);
    }

    // Wayland cannot move the pointer, so the menu's cursor follows the pointer only when the pointer itself moves.
    std::pair<int32_t, int32_t> Pointer = ScreenCursor(Window);
    std::pair<int32_t, int32_t> Mouse(State.CursorX, State.CursorY);
    // PgPoll reports presses, so a key held from before the menu does nothing.
    // Escape and Backspace choose the default item, Space and Return the selected one, and the left button the one under the cursor.
    static constexpr std::array<int, 7> Keys = { GLFW_KEY_ESCAPE, GLFW_KEY_BACKSPACE, GLFW_KEY_SPACE, GLFW_KEY_ENTER, GLFW_KEY_KP_ENTER, GLFW_KEY_UP, GLFW_KEY_DOWN };
    constexpr size_t MouseButton = Keys.size();
    const auto ReadDown = [Window]
    {
        std::array<bool, Keys.size() + 1> Down{};
        // Alt+Enter switches fullscreen instead of choosing an item.
        const bool bAlt = IsAltDown(Window);
        for (size_t Index = 0; Index < Keys.size(); ++Index)
        {
            const bool bReturn = Keys[Index] == GLFW_KEY_ENTER || Keys[Index] == GLFW_KEY_KP_ENTER;
            Down[Index] = glfwGetKey(Window, Keys[Index]) == GLFW_PRESS && !(bReturn && bAlt);
        }

        Down[MouseButton] = glfwGetMouseButton(Window, GLFW_MOUSE_BUTTON_LEFT) == GLFW_PRESS;
        return Down;
    };

    auto Previous = ReadDown();
    FMenuInput Pending{ .MouseX = Mouse.first, .MouseY = Mouse.second };
    const uint32_t FramePeriod = DisplayFramePeriod();
    FFrameClock Clock(FramePeriod);
    FInputPress AnyInput(Window);
    int64_t IdleLeft = Menu.IdleMilliseconds;
    while (!glfwWindowShouldClose(Window) && !bWorldEndedUnderMenu)
    {
        PollEvents(Window);
        const bool bAnyInput = AnyInput.Poll();
        const auto Down = ReadDown();
        const auto Pressed = [&](const size_t Index) { return Down[Index] && !Previous[Index]; };
        // The pad: the D-pad or the left stick moves, A chooses and B goes back.
        const FGamepadMenuInput Pad = GamepadMenuInput();
        // Start acts as it comes up, so the release that would open the game menu again is spent here.
        Pending.bCancel = Pending.bCancel || Pressed(0) || Pressed(1) || Pad.bBack || (Menu.bStartCancels && IsGamepadActionDown(EAction::Menu));
        Pending.bAccept = Pending.bAccept || Pressed(2) || Pressed(3) || Pressed(4) || Pad.bAccept;
        Pending.bUp = Pending.bUp || Pressed(5) || Pad.bUp;
        Pending.bDown = Pending.bDown || Pressed(6) || Pad.bDown;
        Pending.bClick = Pending.bClick || Pressed(MouseButton);
        Previous = Down;
        const std::pair<int32_t, int32_t> Now = ScreenCursor(Window);
        const bool bPointerMoved = Now != Pointer;
        Pointer = Now;
        Pending.bMouseMoved = Pending.bMouseMoved || bPointerMoved;
        if (bPointerMoved)
        {
            Mouse = Now;
            NoteMouseUsed();
        }

        Pending.MouseX = Mouse.first;
        Pending.MouseY = Mouse.second;
        // MenuStep's draw pass counts the idle time down by the frame and starts it again on any input.
        const uint32_t Elapsed = Clock.Poll(ClockMilliseconds());
        IdleLeft = bAnyInput || Pending.bMouseMoved ? int64_t(Menu.IdleMilliseconds) : IdleLeft - Elapsed;
        if (Menu.IdleMilliseconds != 0 && IdleLeft <= 0)
        {
            State.Result = Menu.IdleResult;
        }

        for (uint32_t Remaining = Elapsed; Remaining != 0 && !State.Result;)
        {
            const uint32_t StepMilliseconds = NextGameStep(Remaining, FramePeriod, false);
            const uint32_t Flashes = State.Flashes;
            Pending.bLeftHeld = glfwGetKey(Window, GLFW_KEY_LEFT) == GLFW_PRESS || Pad.bLeftHeld;
            Pending.bRightHeld = glfwGetKey(Window, GLFW_KEY_RIGHT) == GLFW_PRESS || Pad.bRightHeld;
            Pending.bButtonHeld = glfwGetMouseButton(Window, GLFW_MOUSE_BUTTON_LEFT) == GLFW_PRESS;
            const std::optional<std::pair<int32_t, int32_t>> Jump = Art.Step(Menu, State, Pending, Random, int32_t(StepMilliseconds));
            if (OnStep)
            {
                OnStep(State);
            }

            if (GameAudio && State.Flashes != Flashes)
            {
                GameAudio->PlayMenuFlash();
            }

            if (Jump)
            {
                SetScreenCursor(Window, Jump->first, Jump->second);
                Mouse = *Jump;
                Pointer = ScreenCursor(Window);
            }

            Pending = { .MouseX = Mouse.first, .MouseY = Mouse.second };
        }

        if (Renderer.BeginFrame())
        {
            for (const FHudSprite& Sprite : Art.Draw(Menu, State))
            {
                DrawHudSprite(Renderer, Sprite.Sheet == EHudSheet::VMenu ? Sheets.VMenu : Sheets.Menu, Sprite);
            }

            if (OnDraw)
            {
                OnDraw(State);
            }

            Renderer.EndFrame();
        }

        if (State.Result)
        {
            break;
        }
    }

    Cursor = std::pair(State.CursorX, State.CursorY);
    if (GameAudio && State.Result)
    {
        GameAudio->PlayMenuAccept();
    }

    return State.Result;
}

// MenuAsk at 004228a0: a question with two answers, 30 pixels right of the menu and from 120 down, its title in font 2. True for the first answer.
// MenuExplode at 00421460 sets off explosions over the menu after "Yes, bye."; the port leaves them out and quits at once.
// Gaps leave that many empty rows above the answers.
std::optional<bool> Confirm(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, std::string Title,
    std::string Yes, std::string No, const size_t DefaultItem, const size_t Gaps = 0)
{
    constexpr int32_t Indent = 30;
    constexpr int32_t Top = 120;
    constexpr size_t TitleFont = 2;
    FMenu Menu{
        .Left = MenuLeft + Indent,
        .Top = Top,
        .Right = int32_t(ScreenWidth),
        .Bottom = int32_t(ScreenHeight),
        .StepY = MenuStepY,
        .Title = std::move(Title),
        .TitleFont = TitleFont,
        .DefaultItem = Gaps + DefaultItem,
    };

    Menu.Items.resize(Gaps);
    Menu.Items.push_back({ .Text = std::move(Yes) });
    Menu.Items.push_back({ .Text = std::move(No) });
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    const std::optional<size_t> Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor);
    return Item ? std::optional(*Item == Gaps) : std::nullopt;
}

// SessionDescribeDefault at 00427ad0: the default session's help text.
std::string SessionHelp(const FSession& Session)
{
    const std::string_view DifficultyText = Localize(DifficultyNames[std::min(Session.DifficultyLevel, DifficultyLevelCount - 1)]);
    return Format("%s   (%d:%d:%d)\nEnergy : %d\nShield : %d\nDifficulty : %s ...\n", Session.LevelName, Session.Clock / MillisecondsPerHour,
        Session.Clock % MillisecondsPerHour / MillisecondsPerMinute, Session.Clock % MillisecondsPerMinute / MillisecondsPerSecond, int32_t(Session.Energy),
        int32_t(Session.Shield), DifficultyText);
}

// SessionChoose at 00427c30: up to seven saved sessions with their level and clock, then Back, the default. Returns the chosen session.
// Its own function draws the thumbnail of the session under the cursor at 8, 150.
std::optional<size_t> RunSessionMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random,
    const std::span<const FSession> Settings)
{
    constexpr int32_t Left = 0x109;
    constexpr int32_t Top = 0x46;
    constexpr int32_t StepY = 0x23;
    constexpr size_t MaxSessions = 7;
    constexpr size_t HighlightFont = 4;
    constexpr size_t ItemFont = 3;
    FMenu Menu{
        .Left = Left,
        .Top = Top,
        .Right = int32_t(ScreenWidth),
        .Bottom = int32_t(ScreenHeight),
        .StepY = StepY,
        .Title = "Saved sessions",
        .HighlightFont = HighlightFont,
        .ItemFont = ItemFont,
    };

    for (const FSession& Session : Settings | std::views::take(MaxSessions))
    {
        Menu.Items.push_back({
            .Text = std::format("{}   [{} h {} mn {} sec] ", Session.LevelName, Session.Clock / MillisecondsPerHour, Session.Clock % MillisecondsPerHour / MillisecondsPerMinute,
                Session.Clock % MillisecondsPerMinute / MillisecondsPerSecond),
            .Help = Format("Energy : %d\nShield : %d\nDifficulty : %s ...\n", int32_t(Session.Energy), int32_t(Session.Shield),
                Localize(DifficultyNames[std::min(Session.DifficultyLevel, DifficultyLevelCount - 1)])),
        });
    }

    if (Menu.Items.size() < MaxSessions)
    {
        Menu.Items.emplace_back();
    }

    Menu.Items.push_back({ .Text = "Back" });
    Menu.DefaultItem = Menu.Items.size() - 1;
    std::vector<Gaf::FFrame> Thumbnails;
    std::vector<std::optional<size_t>> ThumbnailOf;
    for (const FSession& Session : Settings | std::views::take(MaxSessions))
    {
        std::optional<std::vector<uint16_t>> Pixels = ReadSessionThumbnail(Session);
        ThumbnailOf.push_back(Pixels ? std::optional(Thumbnails.size()) : std::nullopt);
        if (Pixels)
        {
            // An unused colour key, as the picture is opaque.
            Thumbnails.push_back({ .Width = ThumbnailWidth, .Height = ThumbnailHeight, .ColorKey = UINT16_MAX, .Pixels = std::move(*Pixels) });
        }
    }

    const FSpriteSheet ThumbnailSheet = Thumbnails.empty() ? FSpriteSheet{} : Renderer.CreateSpriteSheet(Thumbnails);
    std::optional<std::pair<int32_t, int32_t>> Cursor = std::pair(int32_t(ScreenWidth) / 2, int32_t(ScreenHeight) / 2);
    const std::optional<size_t> Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor, {}, [&](const FMenuState& State)
    {
        constexpr float ThumbnailX = 8.f;
        constexpr float ThumbnailY = 0x96;
        if (State.UnderCursor && *State.UnderCursor < ThumbnailOf.size() && ThumbnailOf[*State.UnderCursor])
        {
            Renderer.DrawSprite(ThumbnailSheet, *ThumbnailOf[*State.UnderCursor], ThumbnailX, ThumbnailY);
        }
    });

    return Item && *Item < std::min(Settings.size(), MaxSessions) ? Item : std::nullopt;
}

// The menus behind Options (MenuOptions at 004229a0 and the menus it opens): each over the main menus' rectangle, titled Options with the path to it after.
FMenu OptionsMenu(std::string Path, std::string SubPath)
{
    return {
        .Left = MenuLeft,
        .Top = MenuTop,
        .Right = int32_t(ScreenWidth),
        .Bottom = int32_t(ScreenHeight),
        .StepY = MenuStepY,
        .Title = "Options",
        .Path = std::move(Path),
        .SubPath = std::move(SubPath),
    };
}

// The lists among them: 50 pixels right of and 16 above the menu, items 35 apart in fonts 4 and 3.
FMenu OptionsList(std::string Path, std::string SubPath)
{
    constexpr int32_t ListIndent = 0x32;
    constexpr int32_t ListRise = 0x10;
    constexpr int32_t ListStepY = 0x23;
    constexpr size_t ListHighlightFont = 4;
    constexpr size_t ListItemFont = 3;
    FMenu Menu = OptionsMenu(std::move(Path), std::move(SubPath));
    Menu.Left += ListIndent;
    Menu.Top -= ListRise;
    Menu.StepY = ListStepY;
    Menu.HighlightFont = ListHighlightFont;
    Menu.ItemFont = ListItemFont;
    return Menu;
}

// FUN_00420d10: Back ends every one of these menus and is what Escape chooses.
void AddBack(FMenu& Menu, std::string Help = {})
{
    Menu.Items.push_back({ .Text = "Back", .Help = std::move(Help) });
    Menu.DefaultItem = Menu.Items.size() - 1;
}

bool IsBack(const std::optional<size_t> Item, const FMenu& Menu)
{
    return !Item || Item == Menu.DefaultItem;
}

// FUN_00423b20: a Video Details Custom item.
std::string OnOffText(const std::string_view Name, const bool bOn)
{
    return std::format("{} : {}", Localize(Name), Localize(bOn ? "ON" : "OFF"));
}

// Steps and draws a menu without taking its input until Done says so, as the key settings' wait (FUN_00425860) and the text editor (FUN_00425f60) run MenuStep. False when the window closes.
bool ShowMenuUntil(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, const FMenu& Menu, FRandom& Random,
    const std::function<bool(uint32_t)>& Done)
{
    FMenuState State = Art.Start(Menu);
    const uint32_t FramePeriod = DisplayFramePeriod();
    FFrameClock Clock(FramePeriod);
    while (!glfwWindowShouldClose(Window) && !bWorldEndedUnderMenu)
    {
        PollEvents(Window);
        const std::pair<int32_t, int32_t> Mouse = ScreenCursor(Window);
        const uint32_t Elapsed = Clock.Poll(ClockMilliseconds());
        for (uint32_t Remaining = Elapsed; Remaining != 0;)
        {
            const uint32_t StepMilliseconds = NextGameStep(Remaining, FramePeriod, false);
            Art.Step(Menu, State, { .MouseX = Mouse.first, .MouseY = Mouse.second }, Random, int32_t(StepMilliseconds));
        }

        if (Done(Elapsed))
        {
            return true;
        }

        if (Renderer.BeginFrame())
        {
            for (const FHudSprite& Sprite : Art.Draw(Menu, State))
            {
                DrawHudSprite(Renderer, Sprite.Sheet == EHudSheet::VMenu ? Sheets.VMenu : Sheets.Menu, Sprite);
            }

            Renderer.EndFrame();
        }
    }

    return false;
}

// FUN_00425f60 edits an item's text after Prefix, at most MaxLength characters, behind a caret that blinks between | and . every half second.
// Return accepts a text with a letter or digit, its trailing blanks dropped; Escape leaves the old one. Returns the new text when it differs from the old.
// The port refuses the characters a folder name cannot hold, or those Refused names.
std::optional<std::string> EditText(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FMenu Menu, FRandom& Random,
    const size_t Item, const std::string_view Prefix, const std::string_view Old, const size_t MaxLength, const std::string_view Refused = "\\/:*?\"<>|.")
{
    // The item shows 20 characters, prefix included, scrolling to keep the caret in view.
    constexpr size_t VisibleCharacters = 0x14;
    constexpr int32_t BlinkMilliseconds = 500;
    std::string Text(Old);
    size_t Caret = Text.size();
    size_t Scroll = 0;
    char CaretGlyph = '|';
    int32_t Blink = BlinkMilliseconds;
    bool bTyped = false;
    std::optional<std::string> Result;
    bool bCancelled = false;
    static constexpr std::array<int, 8> EditKeys{ GLFW_KEY_ESCAPE, GLFW_KEY_ENTER, GLFW_KEY_KP_ENTER, GLFW_KEY_BACKSPACE, GLFW_KEY_DELETE, GLFW_KEY_HOME, GLFW_KEY_END, GLFW_KEY_LEFT };
    std::array<bool, EditKeys.size() + 1> WasDown{};
    const auto KeysDown = [&]
    {
        std::array<bool, EditKeys.size() + 1> Down{};
        for (size_t Index = 0; Index < EditKeys.size(); ++Index)
        {
            Down[Index] = glfwGetKey(Window, EditKeys[Index]) == GLFW_PRESS;
        }

        Down.back() = glfwGetKey(Window, GLFW_KEY_RIGHT) == GLFW_PRESS;
        return Down;
    };

    WasDown = KeysDown();
    TypedCharacters.clear();
    const GLFWcharfun PreviousChar = glfwSetCharCallback(Window, [](GLFWwindow*, const unsigned int Character)
    {
        constexpr unsigned int FirstPrintable = 0x20;
        constexpr unsigned int LastPrintable = 0x7e;
        if (Character >= FirstPrintable && Character <= LastPrintable)
        {
            TypedCharacters += char(Character);
        }
    });

    const auto Refresh = [&]
    {
        const std::string Shown = std::string(Prefix) + Text.substr(0, Caret) + CaretGlyph + Text.substr(Caret);
        const size_t CaretAt = Prefix.size() + Caret;
        Scroll = CaretAt >= Scroll + VisibleCharacters ? CaretAt + 1 - VisibleCharacters : std::min(Scroll, CaretAt);
        Menu.Items[Item].Text = Shown.substr(Scroll, VisibleCharacters);
        Menu.Items[Item].Help = bTyped ? std::string(Localize("Press ENTER to validate : ")) + Text : "Edit your string.";
    };

    Refresh();
    const bool bOpen = ShowMenuUntil(Window, Renderer, Art, Sheets, Menu, Random, [&](const uint32_t Elapsed)
    {
        const auto Down = KeysDown();
        const auto Pressed = [&](const size_t Index) { return Down[Index] && !WasDown[Index]; };
        bool bEdited = !TypedCharacters.empty();
        for (const char Character : std::exchange(TypedCharacters, {}))
        {
            if (Text.size() < MaxLength && Refused.find(Character) == std::string_view::npos)
            {
                Text.insert(Caret++, 1, Character);
            }
        }

        constexpr size_t EscapeKey = 0;
        constexpr size_t ReturnKey = 1;
        constexpr size_t PadReturnKey = 2;
        constexpr size_t BackspaceKey = 3;
        constexpr size_t DeleteKey = 4;
        constexpr size_t HomeKey = 5;
        constexpr size_t EndKey = 6;
        constexpr size_t LeftKey = 7;
        const size_t RightKey = Down.size() - 1;

        if (Pressed(EscapeKey))
        {
            bCancelled = true;
        }
        else if (Pressed(ReturnKey) || Pressed(PadReturnKey))
        {
            if (std::ranges::any_of(Text, [](const unsigned char Character) { return std::isalnum(Character) != 0; }))
            {
                Text.erase(Text.find_last_not_of(" \t") + 1);
                Result = Text;
            }
        }
        else if (Pressed(BackspaceKey) && Caret > 0)
        {
            Text.erase(--Caret, 1);
        }
        else if (Pressed(DeleteKey) && Caret < Text.size())
        {
            Text.erase(Caret, 1);
        }
        else if (Pressed(HomeKey))
        {
            Caret = 0;
        }
        else if (Pressed(EndKey))
        {
            Caret = Text.size();
        }
        else if (Pressed(LeftKey) && Caret > 0)
        {
            --Caret;
        }
        else if (Pressed(RightKey) && Caret < Text.size())
        {
            ++Caret;
        }

        bEdited = bEdited || std::ranges::any_of(std::views::iota(size_t(0), Down.size()), Pressed);
        WasDown = Down;
        bTyped = bTyped || bEdited;
        Blink -= int32_t(Elapsed);
        if (Blink < 0)
        {
            Blink += BlinkMilliseconds;
            CaretGlyph = CaretGlyph == '|' ? '.' : '|';
        }

        Refresh();
        return bCancelled || Result.has_value();
    });

    glfwSetCharCallback(Window, PreviousChar);
    return bOpen && Result && *Result != Old ? Result : std::nullopt;
}

// A slider menu (the gamma and the volumes): a label over five gaps and Back; Apply takes the value at every step and once more as it closes.
// Returns the last value.
std::optional<int32_t> RunSlider(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, std::string Path,
    std::string SubPath, std::string Label, const int32_t Value, const std::function<void(int32_t)>& Apply)
{
    constexpr size_t SliderGaps = 5;
    FMenu Menu = OptionsMenu(std::move(Path), std::move(SubPath));
    Menu.Items.resize(SliderGaps);
    AddBack(Menu);
    Menu.bSlider = true;
    Menu.SliderLabel = std::move(Label);
    Menu.SliderValue = Value;
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    int32_t Last = Value;
    std::optional<size_t> Item;
    do
    {
        Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor, [&](const FMenuState& State)
        {
            Last = State.SliderValue;
            Apply(Last);
        });

        Menu.SliderValue = Last;
    } while (Item && !IsBack(Item, Menu));

    Apply(Last);
    return Item ? std::optional(Last) : std::nullopt;
}

// MenuVideoDetailsCustom at 00423760: each detail flag ON or OFF; Ground/Smoke details shows flag 0x40 inverted.
void RunDetailsCustomMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings)
{
    struct FDetailItem
    {
        std::string_view Name;
        bool FVideoDetails::* Field = nullptr;
        bool bInverted = false;
    };

    constexpr std::array Details{
        FDetailItem{ .Name = "Shadow", .Field = &FVideoDetails::bShadows },
        FDetailItem{ .Name = "Ground/Smoke details", .Field = &FVideoDetails::bLowDetails, .bInverted = true },
        FDetailItem{ .Name = "Reactor FX", .Field = &FVideoDetails::bReactorFx },
        FDetailItem{ .Name = "HUD Green Info", .Field = &FVideoDetails::bGreenInfo },
        FDetailItem{ .Name = "Translucent Panel", .Field = &FVideoDetails::bTranslucentPanel },
        FDetailItem{ .Name = "TV Borders", .Field = &FVideoDetails::bTvBorders },
        FDetailItem{ .Name = "Gamma FX", .Field = &FVideoDetails::bGammaFx },
    };

    FMenu Menu = OptionsList("/Video/Details", "/Custom");
    for (const FDetailItem& Detail : Details)
    {
        Menu.Items.push_back({ .Text = OnOffText(Detail.Name, Settings.Details.*Detail.Field != Detail.bInverted) });
    }

    AddBack(Menu);
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (std::optional<size_t> Item; !IsBack(Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor), Menu);)
    {
        const FDetailItem& Detail = Details[*Item];
        bool& bFlag = Settings.Details.*Detail.Field;
        bFlag = !bFlag;
        Menu.Items[*Item].Text = OnOffText(Detail.Name, bFlag != Detail.bInverted);
    }
}

// FUN_00423500: the Details help.
std::string DetailsHelp(const FSettings& Settings)
{
    return std::string(Localize("Current Graphic Details : ")) + std::string(Localize(Settings.Details.bLowDetails ? "Low." : "High."));
}

// MenuVideoDetails at 004235a0: High sets flags 0xbe and clears 0x40, Low clears 0xae and sets 0x40 (Translucent Panel stays), and either closes the menu; Custom opens the flags.
void RunDetailsMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings)
{
    enum EItem : size_t
    {
        HighItem,
        LowItem,
        CustomItem,
    };

    FMenu Menu = OptionsMenu("/Video", "/Details");
    Menu.Items = { { .Text = "High", .Help = DetailsHelp(Settings) }, { .Text = "Low", .Help = DetailsHelp(Settings) }, { .Text = "Custom" }, {}, {} };
    AddBack(Menu);
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (std::optional<size_t> Item; !IsBack(Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor), Menu);)
    {
        if (*Item == CustomItem)
        {
            RunDetailsCustomMenu(Window, Renderer, Art, Sheets, Random, Settings);
            continue;
        }

        const bool bHigh = *Item == HighItem;
        FVideoDetails& Details = Settings.Details;
        Details.bShadows = Details.bReactorFx = Details.bGreenInfo = Details.bTvBorders = Details.bGammaFx = bHigh;
        Details.bTranslucentPanel = bHigh || Details.bTranslucentPanel;
        Details.bLowDetails = !bHigh;
        return;
    }
}

// FUN_00422c10, the Video menu: Details, the display's driver, device and mode, and Gamma Correction.
void RunVideoMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings)
{
    enum EItem : size_t
    {
        DetailsItem,
        GammaItem = 4,
    };

    FMenu Menu = OptionsMenu({}, "/Video");
    Menu.Items = {
        { .Text = "Details Options", .Help = DetailsHelp(Settings) },
        { .Text = "Vulkan" },
        { .Text = Renderer.GetDeviceName() },
        { .Text = std::format("{} x {} x {} bits", int32_t(ScreenWidth), int32_t(ScreenHeight), Settings.VideoMode[2]) },
        { .Text = "Gamma Correction" },
    };

    AddBack(Menu);
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (std::optional<size_t> Item; !IsBack(Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor), Menu);)
    {
        if (*Item == DetailsItem)
        {
            RunDetailsMenu(Window, Renderer, Art, Sheets, Random, Settings);
            Menu.Items[DetailsItem].Help = DetailsHelp(Settings);
        }
        else if (*Item == GammaItem)
        {
            // FUN_00423370: the value maps -255..255 onto 0..100; FUN_004234b0 moves all three channels by the change, and the ramp becomes the user's gamma.
            constexpr int32_t GammaSpan = 0x1fe;
            constexpr int32_t GammaOffset = 0xff;
            constexpr int32_t Percent = 100;
            const int32_t Value = (Settings.Gamma[0] + GammaOffset) * Percent / GammaSpan;
            RunSlider(Window, Renderer, Art, Sheets, Random, "/Video", "/Gamma", std::string(Localize("Gamma value : ")), Value, [&](const int32_t Slider)
            {
                const std::array<int32_t, 3>& Ramp = Renderer.GetGamma();
                if (const int32_t Change = Slider * GammaSpan / Percent - Ramp[0] - GammaOffset; Change != 0)
                {
                    Renderer.SetGamma({ Ramp[0] + Change, Ramp[1] + Change, Ramp[2] + Change });
                }
            });

            Settings.Gamma = Renderer.GetGamma();
            Renderer.SetUserGamma(Settings.Gamma);
        }
    }
}

// FUN_004244e0, FUN_00424ac0 and FUN_00424c50: a volume from 0 to 0xffff as 0 to 100.
void RunVolumeMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings,
    std::string Path, int FAudioSettings::* const Volume)
{
    constexpr int Percent = 100;
    RunSlider(Window, Renderer, Art, Sheets, Random, std::move(Path), "/Volume", "Volume : ", Settings.Audio.*Volume * Percent / Sound::MaxVolume, [&](const int32_t Value)
    {
        Settings.Audio.*Volume = Value * Sound::MaxVolume / Percent;
        if (GameAudio)
        {
            GameAudio->Apply(Settings.Audio);
        }
    });
}

// FUN_00424280, the music: on or off, and its volume while on.
void RunMusicMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings)
{
    enum EItem : size_t
    {
        SwitchItem,
        VolumeItem,
    };

    FMenu Menu = OptionsMenu("/Audio", "/Music");
    const auto Update = [&]
    {
        const bool bOn = Settings.Audio.bMusic;
        Menu.Items[SwitchItem] = { .Text = bOn ? "Music : ON" : "Music : OFF", .Help = bOn ? "Select to desactivate Music." : "Select to activate Music." };
        Menu.Items[VolumeItem] = { .Text = "Tune Music Volume", .Help = bOn ? "" : "Music is desactivated." };
    };

    Menu.Items.resize(5);
    AddBack(Menu);
    Update();
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (std::optional<size_t> Item; !IsBack(Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor), Menu);)
    {
        if (*Item == SwitchItem)
        {
            Settings.Audio.bMusic = !Settings.Audio.bMusic;
            if (GameAudio)
            {
                GameAudio->Apply(Settings.Audio);
                GameAudio->SetMusicOn(Settings.Audio.bMusic);
            }

            Update();
        }
        else if (*Item == VolumeItem && Settings.Audio.bMusic)
        {
            RunVolumeMenu(Window, Renderer, Art, Sheets, Random, Settings, "/Audio/Music", &FAudioSettings::MusicVolume);
        }
    }
}

// FUN_00424dc0, the voices' language: English or Russian (voice-type, written English or French).
void RunVoiceTypeMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings)
{
    constexpr uint32_t SecondLanguage = 2;
    const std::string Help = Format("Current voice type is %s.", Localize(Settings.Audio.VoiceType == SecondLanguage ? "Russian" : "English"));
    FMenu Menu = OptionsMenu("/Audio/Voices", "/Type");
    Menu.Items = { { .Text = "English", .Help = Help }, { .Text = "Russian", .Help = Help }, {}, {}, {} };
    AddBack(Menu);
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    if (const std::optional<size_t> Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor); !IsBack(Item, Menu))
    {
        Settings.Audio.VoiceType = uint32_t(*Item) + 1;
        if (GameAudio)
        {
            GameAudio->Apply(Settings.Audio);
        }
    }
}

// FUN_004246b0, the sound effects and the voices: each on or off, their volumes and the voice type while on.
// Switching the voices sets the help of the second item, not the fourth, as the original does.
void RunEffectsMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings)
{
    enum EItem : size_t
    {
        EffectsItem,
        EffectsVolumeItem,
        VoicesItem,
        VoicesVolumeItem,
        VoiceTypeItem,
    };

    constexpr std::string_view EffectsRemoved = "Sound FX are removed.";
    constexpr std::string_view VoicesRemoved = "Voices are removed.";
    FMenu Menu = OptionsMenu("/Audio", "/FX,Voices");
    const bool bEffects = Settings.Audio.bSoundFx;
    const bool bVoices = Settings.Audio.bVoices;
    Menu.Items = {
        { .Text = bEffects ? "Sound FX : ON" : "Sound FX : OFF", .Help = bEffects ? "Select to remove Sound FX." : "Select to activate Sound FX." },
        { .Text = "Tune Sound FX Volume", .Help = bEffects ? "" : std::string(EffectsRemoved) },
        { .Text = bVoices ? "Voices : ON" : "Voices : OFF", .Help = bVoices ? "Select to remove Voices." : "Select to activate Voices." },
        { .Text = "Tune Voices Volume", .Help = bVoices ? "" : std::string(VoicesRemoved) },
        { .Text = "Voice type", .Help = bVoices ? "" : std::string(VoicesRemoved) },
    };

    AddBack(Menu);
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (std::optional<size_t> Item; !IsBack(Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor), Menu);)
    {
        if (*Item == EffectsItem)
        {
            bool& bOn = Settings.Audio.bSoundFx;
            bOn = !bOn;
            Menu.Items[EffectsItem] = { .Text = bOn ? "Sound FX : ON" : "Sound FX : OFF", .Help = bOn ? "Select to remove Sound FX." : "Select to activate Sound FX." };
            Menu.Items[EffectsVolumeItem].Help = bOn ? "" : std::string(EffectsRemoved);
        }
        else if (*Item == VoicesItem)
        {
            bool& bOn = Settings.Audio.bVoices;
            bOn = !bOn;
            Menu.Items[VoicesItem] = { .Text = bOn ? "Voices : ON" : "Voices : OFF", .Help = bOn ? "Select to remove Voices." : "Select to activate Voices." };
            Menu.Items[EffectsVolumeItem].Help = bOn ? "" : std::string(VoicesRemoved);
        }
        else if (*Item == EffectsVolumeItem && Settings.Audio.bSoundFx)
        {
            RunVolumeMenu(Window, Renderer, Art, Sheets, Random, Settings, "/Audio/FX", &FAudioSettings::SoundFxVolume);
        }
        else if (*Item == VoicesVolumeItem && Settings.Audio.bVoices)
        {
            RunVolumeMenu(Window, Renderer, Art, Sheets, Random, Settings, "/Audio/Voices", &FAudioSettings::VoicesVolume);
        }
        else if (*Item == VoiceTypeItem && Settings.Audio.bVoices)
        {
            RunVoiceTypeMenu(Window, Renderer, Art, Sheets, Random, Settings);
        }

        if (GameAudio)
        {
            GameAudio->Apply(Settings.Audio);
        }
    }
}

// FUN_00423e20, the Audio menu: music, effects and voices, and the sound format's quality, frequency and channels.
void RunAudioMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings)
{
    enum EItem : size_t
    {
        MusicItem,
        EffectsItem,
        QualityItem,
        FrequencyItem,
        ChannelsItem,
    };

    constexpr int EightBits = 8;
    constexpr int SixteenBits = 16;
    FMenu Menu = OptionsMenu({}, "/Audio");
    const auto Update = [&]
    {
        Menu.Items[QualityItem].Text = Format("Quality : %d bits", Settings.SoundFormat.bEightBits ? EightBits : SixteenBits);
        Menu.Items[FrequencyItem].Text = Format("Frequency : %d Hz", Settings.SoundFormat.Rate);
        Menu.Items[ChannelsItem].Text = Settings.SoundFormat.bMono ? "Channels : Mono" : "Channels : Stereo";
    };

    Menu.Items = { { .Text = "Music" }, { .Text = "Sound FX, Voices" }, {}, {}, {} };
    AddBack(Menu);
    Update();
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (std::optional<size_t> Item; !IsBack(Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor), Menu);)
    {
        if (*Item == MusicItem)
        {
            RunMusicMenu(Window, Renderer, Art, Sheets, Random, Settings);
        }
        else if (*Item == EffectsItem)
        {
            RunEffectsMenu(Window, Renderer, Art, Sheets, Random, Settings);
        }
        else if (*Item == QualityItem || *Item == FrequencyItem || *Item == ChannelsItem)
        {
            Sound::FOutputFormat& SoundFormat = Settings.SoundFormat;
            if (*Item == QualityItem)
            {
                SoundFormat.bEightBits = !SoundFormat.bEightBits;
            }
            else if (*Item == FrequencyItem)
            {
                SoundFormat.Rate = SoundFormat.Rate == Sound::FOutputFormat::LowRate ? Sound::FOutputFormat::HighRate : Sound::FOutputFormat::LowRate;
            }
            else
            {
                SoundFormat.bMono = !SoundFormat.bMono;
            }

            // The original reopens the sound only for Channels, so its Quality and Frequency wait for that; the port reopens it for each.
            if (GameAudio)
            {
                GameAudio->SetOutputFormat(SoundFormat);
            }
        }

        Update();
    }
}

// FUN_00425650: one page of the key settings, from the action setting at First: six of those the device lists, then [Next ...] while more follow, then Back.
// Returns the settings shown and where the next page starts.
std::pair<std::vector<size_t>, size_t> FillKeyPage(FMenu& Menu, const FSettings& Settings, const size_t First)
{
    constexpr size_t PageSize = 6;
    const std::span<const FActionSetting> All = ActionSettings();
    Menu.Items.clear();
    std::vector<size_t> Shown;
    size_t Next = First;
    for (; Next < All.size() && Shown.size() < PageSize; ++Next)
    {
        if (!ListsSetting(All[Next], EInputDevice::Keyboard))
        {
            continue;
        }

        const FBinding& Binding = Settings.Controls()[size_t(All[Next].Action)];
        Menu.Items.push_back({
            .Text = std::format("{} : {}", Localize(All[Next].Name), BindingName(Binding)),
            .Help = "Modify setting.",
        });

        Shown.push_back(Next);
    }

    while (Next < All.size() && !ListsSetting(All[Next], EInputDevice::Keyboard))
    {
        ++Next;
    }

    if (Next < All.size())
    {
        Menu.Items.push_back({ .Text = "[Next ...]", .Help = "Other settings ..." });
    }

    AddBack(Menu);
    return { Shown, Next };
}

// FUN_004253f0, the key settings: choosing one waits for a key or button and binds it alone (a fixed binding stays); [Next ...] pages on and Back pages back, then leaves.
// The original lists the device in use; the port lists the keyboard's table, every action of which takes a key or a mouse button.
void RunKeySettingsMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings)
{
    FMenu Menu = OptionsList("/Control", "/Settings");
    std::vector<size_t> Pages{ 0 };
    auto [Shown, Next] = FillKeyPage(Menu, Settings, Pages.back());
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (;;)
    {
        const std::optional<size_t> Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor);
        if (!Item)
        {
            return;
        }

        if (Item == Menu.DefaultItem)
        {
            if (Pages.size() == 1)
            {
                return;
            }

            Pages.pop_back();
        }
        else if (*Item >= Shown.size())
        {
            Pages.push_back(Next);
        }
        else
        {
            const FActionSetting& Setting = ActionSettings()[Shown[*Item]];
            Menu.Items[*Item] = { .Text = std::format("{} : ", Localize(Setting.Name)), .Help = "Waiting key or button event ..." };
            // FUN_00425860 waits for every key and button to be up, then for one to go down.
            // The port binds a key pressed with Alt, Shift or Ctrl held as that combination, and a modifier alone once it is released by itself.
            bool bReleased = false;
            std::optional<uint32_t> LoneModifier;
            FBinding Binding;

            if (!ShowMenuUntil(Window, Renderer, Art, Sheets, Menu, Random, [&](uint32_t)
            {
                if (!bReleased)
                {
                    bReleased = !FirstCodeDown(Window);
                    return false;
                }

                const std::optional<uint32_t> Modifier = HeldModifier(Window);
                if (const std::optional<uint32_t> Code = FirstCodeDown(Window, false))
                {
                    Binding = { .Code = *Code, .Modifier = Modifier.value_or(0) };
                    return true;
                }

                if (Modifier)
                {
                    LoneModifier = Modifier;
                    return false;
                }

                Binding = { .Code = LoneModifier.value_or(0) };
                return LoneModifier.has_value();
            }))
            {
                return;
            }

            Settings.Bindings.BindAlone(EInputDevice::Keyboard, Setting.Action, Binding);
        }

        std::tie(Shown, Next) = FillKeyPage(Menu, Settings, Pages.back());
    }
}

// FUN_00424f30, the Control menu: the device, the direction (absolute or relative, which the mouse keeps absolute), the key settings and their defaults.
// It shows the device's picture from menu.gaf (animations 2, 3 and 7) at the screen's bottom left.
// The port plays with every device at once, so the device items do nothing and the keyboard's picture stays; the direction applies whenever the keys steer.
void RunControlMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings)
{
    enum EItem : size_t
    {
        KeyboardItem,
        MouseItem,
        JoypadItem,
        DirectionItem,
        KeySettingsItem,
        DefaultsItem,
    };

    constexpr int32_t ControlRise = 8;
    constexpr int32_t ControlStepY = 0x28;
    FMenu Menu = OptionsMenu({}, "/Control");
    Menu.Top -= ControlRise;
    Menu.StepY = ControlStepY;
    Menu.Items = {
        { .Text = "Use Keyboard", .Help = "Select to play with Keyboard." },
        { .Text = "Use Mouse", .Help = "Select to play with Mouse." },
        { .Text = "Use JoyPad", .Help = "Select to play with Joypad." },
        {},
        { .Text = "Key settings" },
        { .Text = "Restore default settings" },
    };

    AddBack(Menu);
    const auto Update = [&]
    {
        Menu.Items[DirectionItem] = Settings.bAbsolute ? FMenuItem{ .Text = "Direction : ABSOLUTE" }
                                                       : FMenuItem{ .Text = "Direction : RELATIVE", .Help = "Turning left or right is relative to the Vyruz direction." };
        constexpr size_t KeyboardPicture = 2;
        Menu.Picture = KeyboardPicture;
    };

    Update();
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (std::optional<size_t> Item; !IsBack(Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor), Menu);)
    {
        if (*Item == DirectionItem)
        {
            Settings.bAbsolute = !Settings.bAbsolute;
        }
        else if (*Item == KeySettingsItem)
        {
            RunKeySettingsMenu(Window, Renderer, Art, Sheets, Random, Settings);
        }
        else if (*Item == DefaultsItem)
        {
            constexpr size_t No = 1;
            const std::optional<bool> Restore = Confirm(Window, Renderer, Art, Sheets, Random, "Restore default key settings ?", "Yes", "No", No);
            if (Restore && *Restore)
            {
                Settings.Bindings.Keyboard = FKeyBindings::DefaultTable(EInputDevice::Keyboard);
            }
        }

        Update();
    }
}

// The session folders, each a player name (FUN_0042b540 lists session\*).
std::vector<std::string> SessionNames(const FSettings& Settings)
{
    std::vector<std::string> Names;
    std::error_code Error;
    for (const std::filesystem::directory_entry& Entry : std::filesystem::directory_iterator(Settings.Folder.parent_path(), Error))
    {
        if (Entry.is_directory(Error))
        {
            Names.push_back(Entry.path().filename().string());
        }
    }

    return Names;
}

void SetPlayerName(FSettings& Settings, std::string Name)
{
    Settings.Folder = Settings.Folder.parent_path() / Name;
    Settings.PlayerName = std::move(Name);
}

// FUN_00426cd0: the names to choose one from, or to delete one with its sessions after asking.
void RunNameListMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings,
    std::vector<std::string>& Names, const bool bDelete)
{
    constexpr size_t MaxNames = 7;
    FMenu Menu = OptionsList("/Session/Name", "/Select");
    const std::string Help = Format("Current name : %s", Settings.PlayerName);
    for (const std::string& Name : Names | std::views::take(MaxNames))
    {
        Menu.Items.push_back({ .Text = Name, .Help = Help });
    }

    if (Menu.Items.size() < MaxNames && !Names.empty())
    {
        Menu.Items.emplace_back();
    }

    AddBack(Menu, Names.empty() ? "No name to select." : "");
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (std::optional<size_t> Item; !IsBack(Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor), Menu);)
    {
        if (*Item >= Names.size())
        {
            continue;
        }

        if (!bDelete)
        {
            SetPlayerName(Settings, Names[*Item]);
            return;
        }

        constexpr size_t No = 1;
        const std::optional<bool> Delete = Confirm(Window, Renderer, Art, Sheets, Random, Format("Delete '%s' saved sessions ?", Names[*Item]), "Yes", "No", No);
        if (Delete && *Delete)
        {
            std::error_code Error;
            std::filesystem::remove_all(Settings.Folder.parent_path() / Names[*Item], Error);
            Names.erase(Names.begin() + std::ptrdiff_t(*Item));
            Menu.Items.erase(Menu.Items.begin() + std::ptrdiff_t(*Item));
            Menu.Items.insert(Menu.Items.begin() + std::ptrdiff_t(std::min(Names.size(), MaxNames)), FMenuItem{});
            Menu.DefaultItem = Menu.Items.size() - 1;
        }
    }
}

// FUN_004268c0, the player names: select one, add one (up to seven) or delete one.
void RunNameMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings)
{
    enum EItem : size_t
    {
        SelectItem,
        AddItem,
        DeleteItem,
    };

    constexpr size_t MaxNames = 7;
    std::vector<std::string> Names = SessionNames(Settings);
    FMenu Menu = OptionsMenu("/Session", "/Name");
    const auto Update = [&]
    {
        const std::string Help = Format("Current name : %s", Settings.PlayerName);
        Menu.Items = { { .Text = "Select player name", .Help = Help }, { .Text = "Add new name", .Help = Help }, { .Text = "Delete name", .Help = Help }, {}, {} };
        AddBack(Menu);
    };

    Update();
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (std::optional<size_t> Item; !IsBack(Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor), Menu);)
    {
        if (*Item == SelectItem || *Item == DeleteItem)
        {
            RunNameListMenu(Window, Renderer, Art, Sheets, Random, Settings, Names, *Item == DeleteItem);
            Update();
        }
        else if (*Item == AddItem && Names.size() >= MaxNames)
        {
            Menu.Items[AddItem].Help = "Cannot add more name.";
        }
        else if (*Item == AddItem)
        {
            const std::optional<std::string> Name = EditText(Window, Renderer, Art, Sheets, Menu, Random, AddItem, Localize("New name : "), "", MaxPlayerNameLength);
            if (Name && !std::ranges::contains(Names, *Name))
            {
                Names.push_back(*Name);
                SetPlayerName(Settings, *Name);
                std::error_code Error;
                std::filesystem::create_directories(Settings.Folder, Error);
            }

            Update();
        }
    }
}

// FUN_00426fa0: the four difficulty levels and their help texts.
void RunDifficultyMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings)
{
    FMenu Menu = OptionsMenu("/Session", "/Difficulty");
    for (size_t Level = 0; Level < DifficultyLevelCount; ++Level)
    {
        Menu.Items.push_back({ .Text = std::string(DifficultyNames[Level]), .Help = std::string(DifficultyHelps[Level]) });
    }

    Menu.Items.emplace_back();
    AddBack(Menu);
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    if (const std::optional<size_t> Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor); !IsBack(Item, Menu) && *Item < DifficultyLevelCount)
    {
        Settings.DifficultyLevel = *Item;
    }
}

// FUN_00425b40, User settings: the player's name, which a running game cannot change, the difficulty and the registration key.
// The original also locks the difficulty during a game; the port lets it change and applies it as the game resumes.
void RunUserMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings, const bool bInGame)
{
    enum EItem : size_t
    {
        NameItem,
        DifficultyItem,
    };

    constexpr std::string_view InGameHelp = "Cannot change this setting during the game.";
    FMenu Menu = OptionsMenu({}, "/Session");
    const auto Update = [&]
    {
        Menu.Items = {
            { .Text = Format("Name : %s", Settings.PlayerName), .Help = bInGame ? std::string(InGameHelp) : "Add, delete or select player name." },
            { .Text = Format("Difficulty : %s", Localize(DifficultyNames[Settings.DifficultyLevel])), .Help = "Select to change difficulty level." },
            { .Text = "Registration key", .Help = "No key." },
            {},
            {},
        };

        AddBack(Menu);
    };

    Update();
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (std::optional<size_t> Item; !IsBack(Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor), Menu);)
    {
        if (*Item == NameItem && !bInGame)
        {
            RunNameMenu(Window, Renderer, Art, Sheets, Random, Settings);
        }
        else if (*Item == DifficultyItem)
        {
            RunDifficultyMenu(Window, Renderer, Art, Sheets, Random, Settings);
        }

        Update();
    }
}

// FUN_004259f0, Language: English or Russian, switched at once by LanguageSet (00401000). The texts are the archive's, so Russian needs the Russian data's Cyrillic fonts.
void RunLanguageMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings)
{
    const std::string Help = Format("Current language is %s.", GetLanguage() == ELanguage::Russian ? Localize("Russian") : "English");
    FMenu Menu = OptionsMenu({}, "/Language");
    Menu.Items = { { .Text = "English", .Help = Help }, { .Text = "Russian", .Help = Help } };
    AddBack(Menu);
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    // The port stays in English when the archive cannot draw Russian.
    if (const std::optional<size_t> Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor);
        !IsBack(Item, Menu) && (ELanguage(*Item + 1) != ELanguage::Russian || Art.HasCyrillic()))
    {
        Settings.Language = uint32_t(*Item) + 1;
        SetLanguage(ELanguage(Settings.Language));
    }
}

// MenuOptions at 004229a0: Video, Audio (with a sound driver), Control, User settings and Language, then Back, which writes vzconf.txt (ConfigSave).
void RunOptionsMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings, const bool bInGame)
{
    enum EItem : size_t
    {
        VideoItem,
        AudioItem,
        ControlItem,
        UserItem,
        LanguageItem,
    };

    FMenu Menu = OptionsMenu({}, {});
    Menu.Items = {
        { .Text = "Video", .Help = "Details, Device, Video Mode, Gamma." },
        { .Text = "Audio", .Help = GameAudio ? "Music, Sound FX, Quality, Frequency, Mono/Stereo." : "Sound driver (DirectSound) is unavalaible." },
        { .Text = "Control", .Help = "Input device, Key settings." },
        { .Text = "User settings", .Help = "User name, Game difficulty level." },
        { .Text = "Language", .Help = "English." },
    };

    AddBack(Menu);
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (std::optional<size_t> Item; !IsBack(Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor), Menu);)
    {
        if (*Item == VideoItem)
        {
            RunVideoMenu(Window, Renderer, Art, Sheets, Random, Settings);
        }
        else if (*Item == AudioItem && GameAudio)
        {
            RunAudioMenu(Window, Renderer, Art, Sheets, Random, Settings);
        }
        else if (*Item == ControlItem)
        {
            RunControlMenu(Window, Renderer, Art, Sheets, Random, Settings);
        }
        else if (*Item == UserItem)
        {
            RunUserMenu(Window, Renderer, Art, Sheets, Random, Settings, bInGame);
        }
        else if (*Item == LanguageItem)
        {
            RunLanguageMenu(Window, Renderer, Art, Sheets, Random, Settings);
        }
    }

    SaveSettings(Settings);
}

// MenuExtras at 00427820, the extras: Scores, Credits, Intro, Slide Show while vz-slide.rsc is there, and Demo, then Back, the default.
// The original's Russian build prints this menu's title and its Scores and Intro items in Russian even in English; the port keeps English there, which the English data can draw. The demo is played by the main menu's caller.
bool RunExtrasMenu(GLFWwindow* const Window, FRenderer& Renderer, FResourceArchive& Archive, const FMenuArt& Art, FMenuSheets& Sheets, FRandom& Random,
    const std::filesystem::path& DataFolder)
{
    enum EItem : size_t
    {
        ScoresItem,
        CreditsItem,
        IntroItem,
        SlidesItem,
    };

    // SlidesPresent (00404a60) offers the slide show while vz-slide.rsc is there; the port also needs a slide in it that loads.
    const std::vector<Gaf::FFrame> Slides = LoadSlides(DataFolder);
    const bool bSlides = !Slides.empty();

    FMenu Menu{
        .Left = MenuLeft,
        .Top = MenuTop,
        .Right = int32_t(ScreenWidth),
        .Bottom = int32_t(ScreenHeight),
        .StepY = MenuStepY,
        .Title = "Extras",
        .Items = {
            { .Text = "Scores" },
            { .Text = "Credits" },
            { .Text = "Intro", .Help = FindIntro(DataFolder) ? "Select to view intro animation." : "Intro animation file is not present." },
        },
    };

    if (bSlides)
    {
        Menu.Items.push_back({ .Text = "Slide Show" });
    }

    const size_t DemoItem = Menu.Items.size();
    Menu.Items.push_back({ .Text = "Demo", .Help = "Auto-playing game demo." });
    if (!bSlides)
    {
        Menu.Items.emplace_back();
    }

    Menu.Items.push_back({ .Text = "Back" });
    Menu.DefaultItem = Menu.Items.size() - 1;
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (;;)
    {
        const std::optional<size_t> Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor);
        if (!Item || *Item == *Menu.DefaultItem || *Item == DemoItem)
        {
            return Item == DemoItem;
        }

        if (*Item == ScoresItem)
        {
            ShowScores(Window, Renderer, Archive, Art, std::nullopt);
        }
        else if (*Item == CreditsItem)
        {
            ShowCredits(Window, Renderer, Archive, Art);
        }
        else if (*Item == IntroItem && FindIntro(DataFolder))
        {
            PlayIntro(Window, Renderer, DataFolder);
            Sheets = CreateMenuSheets(Renderer, Art);
        }
        else if (*Item == SlidesItem && bSlides)
        {
            ShowSlides(Window, Renderer, Slides);
            Sheets = CreateMenuSheets(Renderer, Art);
        }
    }
}

// The port's Co-op menu: hosting a game with its lobby, or joining one the LAN offers or an address names. The link of the game to play, or none for Back.
// Loaded is the saved game Load Game chose, which everyone then plays on from.
std::unique_ptr<FCoopLink> RunCoopLobby(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, FMenuSheets& Sheets, FRandom& Random, const FSettings& Settings,
    std::optional<FSession>& Loaded)
{
    std::unique_ptr<FCoopLink> Link = FCoopLink::Host(Net::DefaultPort, Settings.PlayerName);
    constexpr size_t StartItem = 0;
    constexpr size_t LoadItem = 1;
    constexpr size_t FirstMemberItem = 2;
    constexpr size_t MemberItems = Net::MaxPeers + 1;
    constexpr size_t BackItem = FirstMemberItem + MemberItems;
    FMenu Menu{
        .Left = MenuLeft,
        .Top = MenuTop,
        .Right = int32_t(ScreenWidth),
        .Bottom = int32_t(ScreenHeight),
        .StepY = MenuStepFor(BackItem + 1),
        .Title = "Cooperative",
        .Items = std::vector<FMenuItem>(BackItem + 1),
        .DefaultItem = BackItem,
    };

    Menu.Items[StartItem] = Link ? FMenuItem{ .Text = "Start Game", .Help = "Everyone in plays from the first level." } : FMenuItem{ .Text = "Back", .Help = "Cannot host on this port." };
    Menu.Items[LoadItem] = Link ? FMenuItem{ .Text = "Load Game", .Help = "Everyone in plays on from a saved game." } : FMenuItem{};
    Menu.Items[BackItem] = { .Text = "Back" };
    const auto Refresh = [&]
    {
        if (!Link)
        {
            return;
        }

        Link->Poll();
        const std::vector<FCoopMember>& Members = Link->GetMembers();
        for (size_t Member = 0; Member < MemberItems; ++Member)
        {
            Menu.Items[FirstMemberItem + Member] = Member < Members.size() ? FMenuItem{ .Text = Members[Member].Name, .Help = Member == 0 ? "Hosting." : "Joined." } : FMenuItem{};
        }
    };

    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (;;)
    {
        Refresh();
        const std::optional<size_t> Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor, [&](const FMenuState&) { Refresh(); });
        if (!Item || *Item == BackItem || !Link)
        {
            return nullptr;
        }

        if (*Item == StartItem)
        {
            return Link;
        }

        if (*Item == LoadItem)
        {
            const std::vector<FSession> Saved = ReadSavedSessions(Settings.Folder);
            // The link goes on under the list, so those who joined are not dropped.
            WorldUnderMenu = [&]
            {
                Link->Poll();
                return false;
            };

            const std::optional<size_t> Index = RunSessionMenu(Window, Renderer, Art, Sheets, Random, Saved);
            WorldUnderMenu = nullptr;
            if (Index)
            {
                Loaded = Saved[*Index];
                return Link;
            }
        }
    }
}

std::unique_ptr<FCoopLink> RunCoopJoin(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, FMenuSheets& Sheets, FRandom& Random, const FSettings& Settings)
{
    constexpr size_t FoundItems = 4;
    constexpr size_t AddressItem = FoundItems + 1;
    constexpr size_t BackItem = AddressItem + 1;
    constexpr size_t MaxAddressLength = 40;
    // The address typed last, kept for the next search.
    static std::string Address;
    Net::FDiscovery Discovery;
    Discovery.Search();
    FMenu Menu{
        .Left = MenuLeft,
        .Top = MenuTop,
        .Right = int32_t(ScreenWidth),
        .Bottom = int32_t(ScreenHeight),
        .StepY = MenuStepFor(BackItem + 1),
        .Title = "Cooperative",
        .Items = std::vector<FMenuItem>(BackItem + 1),
        .DefaultItem = BackItem,
        .StartItem = AddressItem,
    };

    Menu.Items[BackItem] = { .Text = "Back" };
    std::string Problem;
    const auto Refresh = [&]
    {
        Discovery.Poll(ClockMilliseconds());
        const std::vector<Net::FFoundGame>& Found = Discovery.GetFound();
        for (size_t Game = 0; Game < FoundItems; ++Game)
        {
            Menu.Items[Game] = Game < Found.size() ? FMenuItem{ .Text = Format("Game of %s", Found[Game].Name), .Help = Found[Game].Address }
                                                   : Game == 0 ? FMenuItem{ .Text = "Looking for games ..." } : FMenuItem{};
        }

        Menu.Items[AddressItem] = { .Text = std::string(Localize("Address : ")) + Address, .Help = Problem.empty() ? std::string("Type the host's address, as 192.168.1.20.") : Problem };
    };

    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (;;)
    {
        Refresh();
        const std::optional<size_t> Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor, [&](const FMenuState&) { Refresh(); });
        if (!Item || *Item == BackItem)
        {
            return nullptr;
        }

        std::string Target;
        if (*Item < FoundItems && *Item < Discovery.GetFound().size())
        {
            Target = Discovery.GetFound()[*Item].Address;
        }
        else if (*Item == AddressItem)
        {
            std::optional<std::string> Typed = EditText(Window, Renderer, Art, Sheets, Menu, Random, AddressItem, Localize("Address : "), Address, MaxAddressLength, "\\/*?\"<>| ");
            if (!Typed)
            {
                continue;
            }

            Address = std::move(*Typed);
            Target = Address;
        }

        const std::optional<std::pair<std::string, uint16_t>> Parsed = Net::ParseAddress(Target);
        if (!Parsed)
        {
            continue;
        }

        std::unique_ptr<FCoopLink> Link = FCoopLink::Join(Parsed->first, Parsed->second, Settings.PlayerName);
        if (!Link)
        {
            Problem = "Cannot reach the host.";
            continue;
        }

        // Joining, then waiting for the host to start; Escape gives up.
        FMenu Waiting = Menu;
        for (FMenuItem& Shown : Waiting.Items)
        {
            Shown = {};
        }

        bool bCancelled = false;
        ShowMenuUntil(Window, Renderer, Art, Sheets, Waiting, Random, [&](uint32_t)
        {
            Link->Poll();
            Waiting.Items[0] = { .Text = Link->IsJoined() ? "Joined !" : "Joining ..." };
            Waiting.Items[1] = { .Text = Link->IsJoined() ? "Waiting for the host ..." : "" };
            bCancelled = glfwGetKey(Window, GLFW_KEY_ESCAPE) == GLFW_PRESS || GamepadMenuInput().bBack;
            return bCancelled || Link->IsLost() || Link->HasLevel();
        });

        if (Link->HasLevel())
        {
            return Link;
        }

        Problem = bCancelled ? std::string() : !Link->GetRefusal().empty() ? Link->GetRefusal() : std::string("Cannot reach the host.");
    }
}

std::unique_ptr<FCoopLink> RunCoopMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, FMenuSheets& Sheets, FRandom& Random, const FSettings& Settings,
    std::optional<FSession>& Loaded)
{
    enum EItem : size_t
    {
        HostItem,
        JoinItem,
        GapItem,
        BackItem,
    };

    FMenu Menu{
        .Left = MenuLeft,
        .Top = MenuTop,
        .Right = int32_t(ScreenWidth),
        .Bottom = int32_t(ScreenHeight),
        .StepY = MenuStepY,
        .Title = "Cooperative",
        .Items = {
            { .Text = "Host Game", .Help = "Start a new game that friends can join." },
            { .Text = "Join Game", .Help = "Find a game on the network, or type its address." },
            {},
            { .Text = "Back" },
        },
        .DefaultItem = BackItem,
    };

    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (;;)
    {
        const std::optional<size_t> Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor);
        if (!Item || *Item == BackItem)
        {
            return nullptr;
        }

        // The lobby and the search keep running out of focus, as the game will.
        bNetworkAwake = true;
        if (std::unique_ptr<FCoopLink> Link = *Item == HostItem ? RunCoopLobby(Window, Renderer, Art, Sheets, Random, Settings, Loaded) : RunCoopJoin(Window, Renderer, Art, Sheets, Random, Settings))
        {
            return Link;
        }

        bNetworkAwake = false;
    }
}
}

FMenuSheets CreateMenuSheets(FRenderer& Renderer, const FMenuArt& Art)
{
    Renderer.BeginUploadBatch();
    FMenuSheets Sheets{ .Menu = Renderer.CreateSpriteSheet(Art.GetBitmaps(EHudSheet::Menu)), .VMenu = Renderer.CreateSpriteSheet(Art.GetBitmaps(EHudSheet::VMenu)) };
    Renderer.EndUploadBatch();
    return Sheets;
}

// MenuMain at 004271a0, the main menu. Options can change the player, whose default session the menu then offers.
// RandomNext's draws here do not matter, since every level reseeds the generator.
EMenuChoice RunMainMenu(GLFWwindow* const Window, FRenderer& Renderer, FResourceArchive& Archive, const FMenuArt& Art, std::optional<FSession>& Session,
    FSettings& Settings, const std::filesystem::path& DataFolder, FSession& Chosen, std::unique_ptr<FCoopLink>& Coop)
{
    if (GameAudio)
    {
        GameAudio->CenterPans();
    }

    enum EItem : size_t
    {
        RestartItem,
        NewGameItem,
        LoadItem,
        // The port's: co-op over the network.
        CoopItem,
        OptionsItem,
        ExtrasItem,
        ExitItem,
        // Menu +0x58's result when the menu sat idle, which VzMenuLoop takes for the demo.
        IdleDemo = 10,
    };

    std::vector<FSession> Saved = ReadSavedSessions(Settings.Folder);
    // The count stops at the 7 sessions the list shows; the Russian text takes a second plural ending.
    const auto LoadHelp = [&]
    {
        constexpr size_t ListedSessions = 7;
        const std::string_view Plural = Saved.size() > 1 ? "s" : "";
        return Saved.empty() ? std::string("No saved session.")
                             : Format("%d saved session%s available.", std::min(Saved.size(), ListedSessions), Plural, GetLanguage() == ELanguage::Russian ? Plural : "");
    };

    FMenu Menu{
        .Left = MenuLeft,
        .Top = MenuTop,
        .Right = int32_t(ScreenWidth),
        .Bottom = int32_t(ScreenHeight),
        .StepY = MenuStepFor(ExitItem + 1),
        .Items = {
            Session ? FMenuItem{ .Text = "Restart Level", .Help = SessionHelp(*Session) } : FMenuItem{},
            { .Text = "Start New Game" },
            { .Text = "Load Game", .Help = LoadHelp() },
            { .Text = "Cooperative", .Help = "Play the campaign with friends over the network." },
            { .Text = "Options", .Help = "Video, Audio, Control, User settings, Language." },
            { .Text = "Extras", .Help = "Scores, Credits, Intro, Slide Show, Demo." },
            { .Text = "Exit" },
        },
        .DefaultItem = ExitItem,
        .StartItem = Session ? RestartItem : NewGameItem,
        .IdleMilliseconds = 30000,
        .IdleResult = IdleDemo,
    };

    FMenuSheets Sheets = CreateMenuSheets(Renderer, Art);
    FRandom Random;
    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (;;)
    {
        const std::optional<size_t> Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor);
        if (!Item)
        {
            return EMenuChoice::Quit;
        }

        // VzMenuLoop's case 10 plays the intro before the demo, unless Extras' Demo set session +0x20d0 bit 0x2000, which it then clears.
        if (*Item == IdleDemo)
        {
            if (FindIntro(DataFolder))
            {
                PlayIntro(Window, Renderer, DataFolder);
            }

            return EMenuChoice::Demo;
        }

        if (*Item == RestartItem && Session)
        {
            constexpr size_t NoThanks = 1;
            const std::optional<bool> Retry = Confirm(Window, Renderer, Art, Sheets, Random, "Retry level ?", "Yes please !", "No thanks.", NoThanks);
            if (Retry && *Retry)
            {
                Chosen = *Session;
                return EMenuChoice::Session;
            }

            if (!Retry)
            {
                return EMenuChoice::Quit;
            }
        }
        else if (*Item == NewGameItem)
        {
            return EMenuChoice::NewGame;
        }
        else if (*Item == LoadItem)
        {
            // SessionLoad at 0042ba00 in mode 0 chooses a saved session; back in the menu, the list is read again.
            if (const std::optional<size_t> Index = RunSessionMenu(Window, Renderer, Art, Sheets, Random, Saved))
            {
                Chosen = Saved[*Index];
                return EMenuChoice::Session;
            }

            Saved = ReadSavedSessions(Settings.Folder);
            Menu.Items[LoadItem].Help = LoadHelp();
        }
        else if (*Item == CoopItem)
        {
            std::optional<FSession> Loaded;
            if (std::unique_ptr<FCoopLink> Link = RunCoopMenu(Window, Renderer, Art, Sheets, Random, Settings, Loaded))
            {
                Coop = std::move(Link);
                Chosen = Loaded.value_or(FSession{});
                return EMenuChoice::Coop;
            }
        }
        else if (*Item == OptionsItem)
        {
            RunOptionsMenu(Window, Renderer, Art, Sheets, Random, Settings, false);
            Session = ReadSession(DefaultSessionFolder(Settings.Folder));
            Saved = ReadSavedSessions(Settings.Folder);
            Menu.Items[RestartItem] = Session ? FMenuItem{ .Text = "Restart Level", .Help = SessionHelp(*Session) } : FMenuItem{};
            Menu.Items[LoadItem].Help = LoadHelp();
        }
        else if (*Item == ExtrasItem)
        {
            if (RunExtrasMenu(Window, Renderer, Archive, Art, Sheets, Random, DataFolder))
            {
                return EMenuChoice::Demo;
            }
        }
        else if (*Item == ExitItem)
        {
            // The original's default is "Yes, bye.", so Escape twice quit; the port's Escape goes back to the menu.
            constexpr size_t No = 1;
            const std::optional<bool> Exit = Confirm(Window, Renderer, Art, Sheets, Random, "Exit Now ?", "Yes, bye.", "No !", No);
            if (!Exit || *Exit)
            {
                return EMenuChoice::Quit;
            }
        }
    }
}

// FUN_0041e5a0 fading the game menu's backdrop out as MenuGame closes: its background alone, in five steps from 4 down to 0, with fade.wav while the game goes on.
// With Gamma FX the ramp is (step - 4) * 255 / 4 on its own, 50 ms apart; without, the rows at or past the step in every four turn black, 25 ms apart.
void FadeMenuBackdrop(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, const bool bGammaFx, const bool bSound)
{
    constexpr int FadeQuarters = 4;
    constexpr uint32_t GammaFadeStepMilliseconds = 50;
    constexpr uint32_t LineFadeStepMilliseconds = 25;

    if (bSound && GameAudio)
    {
        GameAudio->PlayFade();
    }

    constexpr uint16_t White = 0x7fff;
    const FSpriteSheet Line = Renderer.CreateSpriteSheet({ Gaf::FFrame{ .Width = 1, .Height = 1, .Pixels = { White } } });
    for (int Step = FadeQuarters; Step >= 0 && !glfwWindowShouldClose(Window); --Step)
    {
        PollEvents(Window);
        if (Renderer.BeginFrame())
        {
            for (const FHudSprite& Sprite : Art.DrawBackground())
            {
                DrawHudSprite(Renderer, Sheets.Menu, Sprite);
            }

            if (bGammaFx)
            {
                const int32_t Level = (Step - FadeQuarters) * 0xff / FadeQuarters;
                Renderer.SetGamma({ Level, Level, Level });
            }
            else
            {
                constexpr uint32_t Black = 0;
                for (int Row = 0; Row < int(ScreenHeight); ++Row)
                {
                    if (Row % FadeQuarters >= Step)
                    {
                        Renderer.DrawSprite(Line, 0, 0.f, float(Row), false, false, ESpriteBlend::Opaque, float(ScreenWidth), 1.f, UINT32_MAX, Black);
                    }
                }
            }

            Renderer.EndFrame();
        }

        const uint32_t Start = ClockMilliseconds();
        while (ClockMilliseconds() - Start < (bGammaFx ? GammaFadeStepMilliseconds : LineFadeStepMilliseconds) && !glfwWindowShouldClose(Window))
        {
            PollEvents(Window);
        }
    }
}

// MenuGame at 004223e0, the menu Escape opens during a level: Resume Game, Options, Retry Level (shown while there is a default session, which a running level always has) and End Game.
// A co-op client has no Retry Level: the host's level is everyone's.
std::optional<ELevelEnd> RunGameMenu(GLFWwindow* const Window, FRenderer& Renderer, const FMenuArt& Art, const FMenuSheets& Sheets, FRandom& Random, FSettings& Settings,
    const bool bCanRetry)
{
    if (GameAudio)
    {
        GameAudio->CenterPans();
    }

    enum EItem : size_t
    {
        ResumeItem,
        OptionsItem,
        RetryItem,
        EndItem,
    };

    const FMenu Menu{
        .Left = MenuLeft,
        .Top = MenuTop,
        .Right = int32_t(ScreenWidth),
        .Bottom = int32_t(ScreenHeight),
        .StepY = MenuStepY,
        .Items = {
            { .Text = "Resume Game" },
            { .Text = "Options", .Help = "Video, Audio, Control, User settings, Language." },
            bCanRetry ? FMenuItem{ .Text = "Retry Level" } : FMenuItem{},
            { .Text = "End Game" },
        },
        .DefaultItem = ResumeItem,
        .bStartCancels = true,
    };

    std::optional<std::pair<int32_t, int32_t>> Cursor;
    for (;;)
    {
        const std::optional<size_t> Item = RunMenu(Window, Renderer, Art, Sheets, Menu, Random, Cursor);
        if (!Item)
        {
            return ELevelEnd::Quit;
        }

        if (*Item == ResumeItem)
        {
            return std::nullopt;
        }

        if (*Item == OptionsItem)
        {
            RunOptionsMenu(Window, Renderer, Art, Sheets, Random, Settings, true);
        }

        if (*Item == RetryItem)
        {
            constexpr size_t NoThanks = 1;
            const std::optional<bool> Retry = Confirm(Window, Renderer, Art, Sheets, Random, "Retry level ?", "Yes please !", "No thanks.", NoThanks);
            if (!Retry || *Retry)
            {
                return Retry ? ELevelEnd::Restart : ELevelEnd::Quit;
            }
        }
        else if (*Item == EndItem)
        {
            // The original's default is Yes, so Escape twice ended the game; the port's Escape goes back to the menu, as in the other questions.
            constexpr size_t No = 1;
            const std::optional<bool> End = Confirm(Window, Renderer, Art, Sheets, Random, "End this Game ?", "Yes", "No", No);
            if (!End || *End)
            {
                return End ? ELevelEnd::Menu : ELevelEnd::Quit;
            }
        }
    }
}

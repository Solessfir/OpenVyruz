#include "Game/Audio.h"
#include "Game/Coop.h"
#include "Game/Engine.h"
#include "Game/Extras.h"
#include "Game/Input.h"
#include "Game/Language.h"
#include "Game/Level.h"
#include "Game/LevelLoop.h"
#include "Game/Loop.h"
#include "Game/Menu.h"
#include "Game/MenuFlow.h"
#include "Game/Panel.h"
#include "Game/Session.h"
#include "Game/Settings.h"
#include "Game/Verify.h"
#include "Pg/File.h"
#include "Pg/ResourceArchive.h"
#include "Platform/Window.h"
#include "Render/Renderer.h"
#include "Tools/Compress.h"
#include "Tools/Extract.h"

#include <GLFW/glfw3.h>
#include <GamepadMappings.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{
struct FLaunchOptions
{
    std::optional<std::filesystem::path> DataPath;

    std::string LevelPath = "underground\\t1u1";
    std::optional<std::pair<float, float>> Start;
    FCheats Cheats;

    // --level and --start skip the main menu at startup, --skipIntro only the intro before it.
    bool bSkipMenu = false;
    bool bSkipIntro = false;
    bool bWindowed = false;

    // A co-op game over the network (Coop.md).
    bool bHostCoop = false;
    std::optional<std::string> JoinAddress;

    bool bVerifyGafs = false;
    bool bVerifyLevels = false;
    bool bVerifyGame = false;
    bool bVerifyIntro = false;
    std::optional<std::string> DumpGafPath;
};

constexpr std::array<std::pair<std::string_view, bool FLaunchOptions::*>, 8> Switches = { {
    { "--host", &FLaunchOptions::bHostCoop },
    { "--verify-gaf", &FLaunchOptions::bVerifyGafs },
    { "--verify-levels", &FLaunchOptions::bVerifyLevels },
    { "--verify-game", &FLaunchOptions::bVerifyGame },
    { "--verify-intro", &FLaunchOptions::bVerifyIntro },
    { "--skipintro", &FLaunchOptions::bSkipIntro },
    { "--skip-intro", &FLaunchOptions::bSkipIntro },
    { "--windowed", &FLaunchOptions::bWindowed },
} };

// Arguments are normalized; Given holds the same ones as typed, for the error messages.
std::expected<FLaunchOptions, std::string> ParseLaunchOptions(const std::span<const std::string> Arguments, const std::span<char* const> Given)
{
    FLaunchOptions Options;
    for (size_t Index = 0; Index < Arguments.size(); ++Index)
    {
        const std::string& Argument = Arguments[Index];
        // A value never reads as an option, except --start's negative coordinates.
        const auto IsOption = [](const std::string& Text) { return Text.starts_with("--") || Text == "-h"; };
        const bool bHasValue = Index + 1 < Arguments.size() && !IsOption(Arguments[Index + 1]);
        const auto Switch = std::ranges::find(Switches, std::string_view(Argument), &std::pair<std::string_view, bool FLaunchOptions::*>::first);

        if (Switch != Switches.end())
        {
            Options.*Switch->second = true;
        }
        else if (bool FCheats::* const Cheat = CheatFlag(Argument))
        {
            Options.Cheats.*Cheat = true;
        }
        else if (Argument == "--join")
        {
            if (!bHasValue || !Net::ParseAddress(Arguments[Index + 1]))
            {
                return std::unexpected("--join takes the host's address, as 192.168.1.20 or 192.168.1.20:47210.");
            }

            Options.JoinAddress = Arguments[++Index];
            Options.bSkipMenu = true;
        }
        else if (Argument == "--dump-gaf" || Argument == "--level" || Argument == "--start")
        {
            if (!bHasValue)
            {
                return std::unexpected(std::format("{} needs a value.", Argument));
            }

            const std::string& Value = Arguments[++Index];
            float X = 0.f;
            float Y = 0.f;

            if (Argument == "--dump-gaf")
            {
                Options.DumpGafPath = Value;
            }
            else if (Argument == "--start" && std::sscanf(Value.c_str(), "%f,%f", &X, &Y) == 2)
            {
                Options.Start = { X, Y };
                Options.bSkipMenu = true;
            }
            else if (Argument == "--start")
            {
                return std::unexpected("--start takes a world position as X,Y.");
            }
            else if (const std::optional<std::string> Level = LevelArgument(Value))
            {
                Options.LevelPath = *Level;
                Options.bSkipMenu = true;
            }
            else
            {
                std::string Message = std::format("--level takes a number from 1 to {}, a level id such as 2.3, or a path such as cave\\t2c1:", CampaignLevels.size());
                for (size_t Number = 0; Number < CampaignLevels.size(); ++Number)
                {
                    Message += std::format("\n  {:2}  {:<5} {}", Number + 1, CampaignLevels[Number].first, CampaignLevels[Number].second);
                }

                return std::unexpected(Message);
            }
        }
        else if (IsOption(Argument) || Argument.starts_with("-"))
        {
            return std::unexpected(std::format("Unknown option {}.", Given[Index]));
        }
        else if (Options.DataPath)
        {
            return std::unexpected(std::format("Two game folders given: {} and {}.", Options.DataPath->string(), Argument));
        }
        else
        {
            Options.DataPath = Argument;
        }
    }

    return Options;
}
}

int main(const int ArgCount, char** const Args)
{
    // Every argument main takes; a new one belongs here too.
    constexpr std::string_view Help = R"(Usage: Vyruz [<game folder>] [options]

Options take one dash or two and any case: -skipIntro, --skipintro and --SkipIntro are the same.

  <game folder>             The folder with vz-data.rsc (or the archive itself), remembered for later runs.
                            Without it: vz-data.rsc beside the executable, else the remembered folder, else a folder picker.

Playing:
  --level <level>           Start straight in a level, skipping the menu: a campaign number from 1 to 24, a level id such as 2.3, or a path such as cave\t2c1.
                            A bad value lists them all.
  --start <x>,<y>           Put the player at that world position as the level starts; skips the menu.
  --skipIntro               Go straight to the main menu, without the story page and the intro.
                            Extras still plays the intro.
  --windowed                Start in a window instead of fullscreen; Alt+Enter or F11 switches either way.
  --coopDummy               Add a second ship that follows the player about, for trying out co-op.
  --host                    Host a co-op game on UDP port 47210, starting at --level or the first level; up to three friends join it.
  --join <address>          Join a co-op game hosted at that address (and port, as 192.168.1.20:47210); the host's levels follow.

Cheats (combine freely, any case; never applied to the demo):
  --godMode                 Energy and shield stay full, so nothing can kill the player.
  --infiniteAmmo            Every ammo the player holds stays full.
  --allWeapons              Every weapon is armed with full ammo at each level start (--allWeapon works too).
  --infiniteMoney           Cash stays at 999999.

Tools (each comes first, runs on its own and exits; anything else on the line is an error):
  --extract <game folder | archive.rsc> [<output folder>]
                            Write the archives as modern files: sprite sheets, JSON, BMFont, WAV, text and Tiled maps.
                            The default output is Extracted beside the input.
  --compress <extracted folder> [<output folder>]
                            Pack an extracted tree, edits included, back into archives the original reads.
                            The default output is Packed beside the tree.
  --verify-extract <game folder>
                            Extract, pack back and check that everything reads the same.
  --verify-gaf, --verify-levels, --verify-game, --verify-intro
                            Decode every sprite file, load every level, replay the demo against the original's records, or decode the intro.
                            Each exits non-zero on any failure.
  --dump-gaf <archive path> List a sprite file's animations with their frame counts and durations.

  -h, --help                Show this list.
)";
    // Options take one dash or two and any case (-skipIntro is --skipintro); values and paths stay as given.
    std::vector<std::string> Arguments;
    for (int Index = 1; Index < ArgCount; ++Index)
    {
        std::string Argument = Args[Index];
        if (Argument.size() > 2 && Argument[0] == '-' && std::isalpha(uint8_t(Argument[1])))
        {
            Argument.insert(0, "-");
        }

        if (Argument.starts_with("--"))
        {
            std::ranges::transform(Argument, Argument.begin(), [](const char Character) { return char(std::tolower(uint8_t(Character))); });
        }

        Arguments.push_back(std::move(Argument));
    }

    const auto Fail = [](const std::string& Message)
    {
        AttachParentConsole();
        std::fprintf(stderr, "%s\nRun with --help for every argument.\n", Message.c_str());
        return 1;
    };

    if (std::ranges::any_of(Arguments, [](const std::string& Argument) { return Argument == "-h" || Argument == "--help"; }))
    {
        AttachParentConsole();
        std::fputs(Help.data(), stdout);
        return 0;
    }

    // A tool runs alone: it comes first and takes only its own operands, none of them an option.
    constexpr std::array<std::string_view, 3> Tools = { "--extract", "--compress", "--verify-extract" };
    for (size_t Index = 1; Index < Arguments.size(); ++Index)
    {
        if (std::ranges::find(Tools, Arguments[Index]) != Tools.end())
        {
            return Fail(std::format("{} runs on its own and must come first.", Arguments[Index]));
        }
    }

    if (!Arguments.empty() && std::ranges::find(Tools, Arguments.front()) != Tools.end())
    {
        const std::string& Tool = Arguments.front();
        const size_t MaxOperands = Tool == "--verify-extract" ? 1 : 2;
        const std::span<const std::string> Operands = std::span(Arguments).subspan(1);

        if (Operands.empty() || Operands.size() > MaxOperands || std::ranges::any_of(Operands, [](const std::string& Operand) { return Operand.starts_with("--"); }))
        {
            return Fail(Tool == "--extract"    ? "Usage: --extract <game folder | archive.rsc> [<output folder>]"
                        : Tool == "--compress" ? "Usage: --compress <extracted folder> [<output folder>]"
                                               : "Usage: --verify-extract <game folder>");
        }

        const std::optional<std::filesystem::path> Output = Operands.size() > 1 ? std::optional<std::filesystem::path>(Operands[1]) : std::nullopt;
        if (Tool == "--extract")
        {
            // The archives as modern files, then exit.
            return RunExtract(Operands[0], Output);
        }

        if (Tool == "--compress")
        {
            // The extracted tree packed back into archives the original reads, then exit.
            return RunCompress(Operands[0], Output);
        }

        // Extract, pack back and compare, then edit a text, an image and a sprite and check they pack.
        AttachParentConsole();
        return VerifyExtractRoundTrip(Operands[0]);
    }

    std::expected<FLaunchOptions, std::string> LaunchOptions = ParseLaunchOptions(Arguments, std::span(Args + 1, Arguments.size()));
    if (!LaunchOptions)
    {
        return Fail(LaunchOptions.error());
    }

    FLaunchOptions& Options = *LaunchOptions;
    const bool bDataPathGiven = Options.DataPath.has_value();
    bool bRememberDataPath = bDataPathGiven;
    const std::filesystem::path GameFolderFile = UserDataDirectory() / "game-folder.txt";

    if (!Options.DataPath)
    {
        const auto Directory = ExecutableDirectory();
        if (!Directory)
        {
            std::fprintf(stderr, "%s\n", Directory.error().c_str());
            return 1;
        }

        Options.DataPath = *Directory / "vz-data.rsc";
        // An installed binary (such as /usr/bin from the Arch package) has no data beside it, so it uses the game folder last given on the command line or picked.
        if (std::error_code Error; !std::filesystem::exists(*Options.DataPath, Error))
        {
            std::string Remembered;
            if (std::ifstream File(GameFolderFile); std::getline(File, Remembered) && !Remembered.empty())
            {
                Options.DataPath = std::filesystem::path(std::u8string(Remembered.begin(), Remembered.end()));
            }
        }
    }
    else
    {
        std::error_code Error;
        if (std::filesystem::is_directory(*Options.DataPath, Error))
        {
            *Options.DataPath /= "vz-data.rsc";
        }
    }

    FResourceArchive Archive;
    // Without a path on the command line, the player picks the game folder until it holds the archive or they cancel.
    while (!Archive.Open(*Options.DataPath))
    {
        const std::optional<std::filesystem::path> Picked = bDataPathGiven ? std::nullopt : PickFolder("Select the Vyruz folder (the one holding vz-data.rsc)");
        if (!Picked)
        {
            std::fprintf(stderr, "Cannot open %s. Pass the game folder holding vz-data.rsc once; later runs remember it.\n", Options.DataPath->string().c_str());
            return 1;
        }

        Options.DataPath = *Picked / "vz-data.rsc";
        bRememberDataPath = true;
    }

    if (bRememberDataPath)
    {
        std::error_code Error;
        std::filesystem::create_directories(GameFolderFile.parent_path(), Error);
        const std::u8string Absolute = std::filesystem::absolute(*Options.DataPath, Error).u8string();
        std::ofstream(GameFolderFile) << std::string(Absolute.begin(), Absolute.end()) << '\n';
    }

    const std::optional<std::vector<uint8_t>> Config = Archive.Read("VZCONF.TXT");
    if (!Config || Config->empty() || (*Config)[0] != '#')
    {
        std::fprintf(stderr, "vz-data.rsc is unreadable: VZCONF.TXT missing or corrupt\n");
        return 1;
    }

    std::printf("vz-data.rsc: %zu entries\n", Archive.GetEntryCount());
    std::fflush(stdout);
    if (Options.bVerifyGafs)
    {
        // The slide show's archive, when it is there, takes the same Targa loader.
        size_t SlidesFailed = 0;
        const size_t SlidesDecoded = LoadSlides(Options.DataPath->parent_path(), &SlidesFailed).size();
        std::printf("Slides: %zu decoded, %zu failed\n", SlidesDecoded, SlidesFailed);
        const int GafResult = VerifyGafs(Archive);
        return SlidesFailed != 0 ? 1 : GafResult;
    }

    if (Options.bVerifyIntro)
    {
        return VerifyIntro(Options.DataPath->parent_path());
    }

    if (Options.DumpGafPath)
    {
        const std::optional<FObjectGaf> Gaf = LoadObjectGaf(Archive, *Options.DumpGafPath);
        if (!Gaf)
        {
            std::fprintf(stderr, "Cannot decode %s\n", Options.DumpGafPath->c_str());
            return 1;
        }

        for (size_t Index = 0; Index < Gaf->Animations.size(); ++Index)
        {
            const Gaf::FAnimation& Animation = Gaf->Animations[Index];
            std::printf("%3zu %-12s %3zu frames, flags %#x, loop %u, durations", Index + 1, Animation.Name.c_str(), Animation.Frames.size(), Animation.Flags,
                Animation.LoopStart);
            for (const Gaf::FAnimationFrame& Frame : Animation.Frames)
            {
                std::printf(" %d", Frame.Duration);
            }

            std::printf("\n");
        }

        const std::optional<std::vector<uint8_t>> File = Archive.Read(*Options.DumpGafPath);
        const std::optional<std::vector<Font::FFont>> Fonts = File ? Font::LoadFonts(*File) : std::nullopt;
        for (size_t Index = 0; Fonts && Index < Fonts->size(); ++Index)
        {
            const Font::FFont& Font = (*Fonts)[Index];
            std::printf("font %zu: flags %#x, advance %d, line %d, mode %u, alpha %#x, diffuse %#08x, specular %#08x\n", Index + 1, Font.Flags, Font.Advance,
                Font.LineHeight, Font.DrawMode, Font.Color.Alpha, Font.Color.Diffuse, Font.Color.Specular);
        }

        return 0;
    }

    if (Options.bVerifyLevels)
    {
        return VerifyLevels(Archive);
    }

    if (Options.bVerifyGame)
    {
        const bool bFrameLoop = VerifyFrameLoop();
        const std::expected<void, std::string> Collision = VerifyTerrainCollision();
        const std::expected<void, std::string> Movement = VerifyPlayerMovement();
        const std::expected<void, std::string> Paths = VerifyPathSearch();
        std::printf("Path search: %s\n", Paths ? "passed" : Paths.error().c_str());
        const std::expected<std::string, std::string> Demo = VerifyDemoReplay(Archive);
        std::printf("Demo replay: %s\n", Demo ? Demo->c_str() : Demo.error().c_str());
        const std::expected<std::string, std::string> Combat = VerifyCombat(Archive);
        std::printf("Combat: %s\n", Combat ? Combat->c_str() : Combat.error().c_str());
        const std::expected<std::string, std::string> Patrols = VerifyPatrols(Archive);
        std::printf("Patrols: %s\n", Patrols ? Patrols->c_str() : Patrols.error().c_str());
        const std::expected<std::string, std::string> Doors = VerifyDoors(Archive);
        std::printf("Gates and lifts: %s\n", Doors ? Doors->c_str() : Doors.error().c_str());
        const std::expected<std::string, std::string> SessionCheck = VerifySessions(Archive);
        std::printf("Sessions: %s\n", SessionCheck ? SessionCheck->c_str() : SessionCheck.error().c_str());
        const bool bScores = VerifyScores();
        std::printf("Scores: %s\n", bScores ? "passed" : "failed");
        const bool bBoundKeys = VerifyBoundKeys();
        std::printf("Bound keys page: %s\n", bBoundKeys ? "passed" : "failed");
        const std::expected<std::string, std::string> InfoScreens = VerifyInfoScreens(Archive);
        std::printf("Inventory and help: %s\n", InfoScreens ? InfoScreens->c_str() : InfoScreens.error().c_str());
        std::printf("Frame loop: %s, terrain collision: %s, player movement: %s\n", bFrameLoop ? "passed" : "failed",
            Collision ? "passed" : Collision.error().c_str(), Movement ? "passed" : Movement.error().c_str());
        return bFrameLoop && Collision && Movement && Paths && Demo && Combat && Patrols && Doors && SessionCheck && bScores && bBoundKeys && InfoScreens ? 0 : 1;
    }

    if (Options.bHostCoop && Options.JoinAddress)
    {
        return Fail("--host and --join do not go together.");
    }

    FSettings Settings = LoadSettings(Archive, Options.DataPath->parent_path());
    // Overlap audio device init and panel/menu GAF decoding with GLFW + Vulkan init on the main thread.
    std::expected<FPanel, std::string> Panel = std::unexpected(std::string("unloaded"));
    std::expected<FMenuArt, std::string> MenuArt = std::unexpected(std::string("unloaded"));
    FAudio Audio(Archive);
    bool bAudioOpened = false;
    std::jthread StartupThread([&]
    {
        if (FResourceArchive BgArchive; BgArchive.Open(*Options.DataPath))
        {
            Panel = FPanel::Load(BgArchive);
            MenuArt = FMenuArt::Load(BgArchive);
        }

        bAudioOpened = Audio.Open(Settings.SoundFormat);
        if (bAudioOpened)
        {
            Audio.Apply(Settings.Audio);
        }
    });

    if (!glfwInit())
    {
        StartupThread.join();
        std::fprintf(stderr, "glfwInit failed\n");
        return 1;
    }

    // GLFW's built-in mappings miss many pads, 8BitDo's among them, which then read only as plain joysticks.
    for (const char* const Mapping : GamepadMappings)
    {
        glfwUpdateGamepadMappings(Mapping);
    }

    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    // Wayland compositors and X11 window managers find the icon through the desktop entry named after this id (Resources/Linux/openvyruz.desktop).
    constexpr const char* AppId = "openvyruz";
    glfwWindowHintString(GLFW_WAYLAND_APP_ID, AppId);
    glfwWindowHintString(GLFW_X11_CLASS_NAME, AppId);
#ifdef _WIN32
    // GLFW keeps a Win32 fullscreen window topmost, so it must minimize when another window takes the focus, or the paused game covers it.
#else
    // Fullscreen stays up when another window takes the focus; the game pauses instead, as it does in a window.
    glfwWindowHint(GLFW_AUTO_ICONIFY, GLFW_FALSE);
#endif
#ifdef _WIN32
    // Hidden until it has gone fullscreen and shown a black frame, so the desktop never sees its white windowed client area.
    // Wayland maps a surface only once it is shown, so there the window starts visible.
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
#endif
    GLFWwindow* const Window = glfwCreateWindow(WindowedPlace.Width, WindowedPlace.Height, "Vyruz", nullptr, nullptr);
    if (!Window)
    {
        StartupThread.join();
        std::fprintf(stderr, "glfwCreateWindow failed\n");
        return 1;
    }

    if (!Options.bWindowed)
    {
        SetFullscreen(Window, true);
    }

    WatchMouseWheel(Window);

    FRenderer Renderer;
    Renderer.Init(Window);
#ifdef _WIN32
    if (Renderer.BeginFrame())
    {
        Renderer.EndFrame();
    }

    // Shown late, it does not come to the front by itself, and the game stands still without the focus.
    glfwShowWindow(Window);
    glfwFocusWindow(Window);
#endif
    StartupThread.join();
    if (!Panel)
    {
        std::fprintf(stderr, "No panel: %s\n", Panel.error().c_str());
    }

    if (!MenuArt)
    {
        std::fprintf(stderr, "No menus: %s\n", MenuArt.error().c_str());
    }

    // The co-op link lives for the whole run; a client plays the levels the host announces.
    std::unique_ptr<FCoopLink> Coop;
    if (Options.bHostCoop && Options.JoinAddress)
    {
        return Fail("--host and --join do not go together.");
    }

    if (Options.bHostCoop)
    {
        Coop = FCoopLink::Host(Net::DefaultPort, Settings.PlayerName);
        Options.bSkipMenu = true;
    }
    else if (Options.JoinAddress)
    {
        const std::optional<std::pair<std::string, uint16_t>> Address = Net::ParseAddress(*Options.JoinAddress);
        Coop = Address ? FCoopLink::Join(Address->first, Address->second, Settings.PlayerName) : nullptr;
        Options.bSkipMenu = true;
    }

    if ((Options.bHostCoop || Options.JoinAddress) && !Coop)
    {
        return Fail("The co-op game could not start its network.");
    }

    bNetworkAwake = Coop != nullptr;

    // A vzconf.txt asking for Russian over the English data plays in English; the setting itself stays, for the original and the Russian data.
    SetLanguage(ELanguage(Settings.Language) == ELanguage::Russian && (!MenuArt || !MenuArt->HasCyrillic()) ? ELanguage::English : ELanguage(Settings.Language));
    Renderer.SetUserGamma(Settings.Gamma);
    if (Panel)
    {
        Panel->SetDetails(Settings.Details);
    }

    if (bAudioOpened)
    {
        GameAudio = &Audio;
    }

    GameFolder = Options.DataPath->parent_path();
    Settings.Folder = PlayerSessionFolder(GameFolder, Settings.PlayerName);
    std::optional<FCarriedPlayer> Carried;
    std::optional<FSession> Session = ReadSession(DefaultSessionFolder(Settings.Folder));
    std::optional<FSession> Restore;
    std::optional<std::vector<FDemoRecord>> Demo;
    // Every level in the archive by file name, so each tower's floors follow each other, for the debug next-level key.
    std::vector<std::string> DebugLevels;
    for (const std::string& Name : Archive.GetNames())
    {
        if (Name.ends_with(".3do"))
        {
            DebugLevels.push_back(Name.substr(0, Name.size() - 4));
        }
    }

    const auto FileName = [](const std::string& Path) { return std::string_view(Path).substr(Path.rfind('\\') + 1); };
    std::ranges::sort(DebugLevels, [&](const std::string& A, const std::string& B) { return std::pair(FileName(A), A) < std::pair(FileName(B), B); });
    for (size_t Index = 0; Index < DebugLevels.size(); ++Index)
    {
        std::printf("Debug level %zu: %s\n", Index + 1, DebugLevels[Index].c_str());
    }

    // VzRun's loop (VzMenuLoop at 00447820): the main menu, then levels until a menu or the game's end brings it back. New Game starts at LevelPath.
    int Result = 0;
    bool bMenu = MenuArt && !Options.bSkipMenu;
    // VzRun shows the story page (ShowStoryPage at 00447c80, read aloud, for up to 30 seconds), then plays the intro, before the main menu; --skipIntro skips both.
    if (bMenu && Panel && !Options.bSkipIntro)
    {
        constexpr int32_t StoryLeft = 0x80;
        constexpr uint32_t StoryMilliseconds = 30000;
        if (GameAudio)
        {
            GameAudio->PlayStoryVoice();
        }

        ShowTextPage(Window, Renderer, Archive, *Panel, "common\\data\\extra\\story.tga", std::format("common\\data\\extra\\story-{}.txt", TextSuffix()), StoryLeft, StoryMilliseconds);
        if (GameAudio)
        {
            GameAudio->StopStoryVoice();
        }

        Renderer.ReleaseSpriteSheets();
    }

    if (bMenu && !Options.bSkipIntro && FindIntro(Options.DataPath->parent_path()))
    {
        PlayIntro(Window, Renderer, Options.DataPath->parent_path());
    }

    // Then MusicLoad and MusicStart, before VzMenuLoop.
    if (GameAudio)
    {
        GameAudio->StartMusic();
    }

    // Whether the next level starts a new game, which shows its level page.
    bool bNewGame = false;
    // A co-op client's next level, as the host announced it.
    std::optional<std::string> CoopPath;
    for (std::string Path = Options.LevelPath;;)
    {
        if (Coop && !Coop->IsHost())
        {
            bMenu = false;
            CoopPath = CoopPath ? CoopPath : WaitForCoopLevel(Window, Renderer, *Coop);
            if (!CoopPath)
            {
                Coop.reset();
                bNetworkAwake = false;
                bMenu = MenuArt.has_value();
                if (!bMenu || glfwWindowShouldClose(Window))
                {
                    break;
                }

                continue;
            }

            Path = *std::exchange(CoopPath, std::nullopt);
        }

        if (bMenu)
        {
            FSession Chosen;
            std::unique_ptr<FCoopLink> MenuCoop;
            const EMenuChoice Choice = RunMainMenu(Window, Renderer, Archive, *MenuArt, Session, Settings, Options.DataPath->parent_path(), Chosen, MenuCoop);
            Renderer.ReleaseSpriteSheets();
            if (Choice == EMenuChoice::Quit)
            {
                break;
            }

            // The Co-op menu's game: a host starts a new game or a saved one; a client goes on to wait for the host's level.
            if (Choice == EMenuChoice::Coop)
            {
                Coop = std::move(MenuCoop);
                bNetworkAwake = true;
                bMenu = false;
                Carried.reset();
                Restore = Chosen.Folder.empty() ? std::nullopt : std::optional(std::move(Chosen));
                Path = Restore ? Restore->LevelPath : Options.LevelPath;
                bNewGame = Coop->IsHost() && !Restore;
                if (!Coop->IsHost())
                {
                    continue;
                }
            }

            // VzMenuLoop's demo: CAVE\DEMO.3DR on the CAVE\DEMO level, then the menu again.
            if (Choice == EMenuChoice::Demo)
            {
                std::expected<std::vector<FDemoRecord>, std::string> Records = LoadDemo(Archive);
                if (!Records)
                {
                    std::fprintf(stderr, "Cannot load recorded demo: %s\n", Records.error().c_str());
                    continue;
                }

                Demo = std::move(*Records);
                Path = "cave\\demo";
                Carried.reset();
                Restore.reset();
                bMenu = false;
            }
            else if (Choice != EMenuChoice::Coop)
            {
                Path = Choice == EMenuChoice::NewGame ? Options.LevelPath : Chosen.LevelPath;
                bNewGame = Choice == EMenuChoice::NewGame;
                Carried.reset();
                Restore = Choice == EMenuChoice::NewGame ? std::nullopt : std::optional(std::move(Chosen));
                bMenu = false;
            }
        }

        // The level's fade in (FUN_0041e5a0) centres the pans.
        if (GameAudio)
        {
            GameAudio->SetLevelZone(Path);
            GameAudio->CenterPans();
        }

        // A level started from a saved game, a loaded one or a retry, takes the session along, which a client starts from as the host does.
        if (Coop && Coop->IsHost())
        {
            std::optional<std::string> Objects = Restore ? ReadSessionObjects(*Restore) : std::nullopt;
            Coop->AnnounceLevel(Path, Objects ? std::optional(FCoopSession{ .LastText = FormatLastText(*Restore, {}), .Objects = std::move(*Objects) }) : std::nullopt);
        }
        else if (Coop)
        {
            Restore.reset();
            const std::optional<FCoopSession>& Shared = Coop->GetLevelSession();
            const std::optional<FSession> Parsed = Shared ? ParseLastText(Shared->LastText) : std::nullopt;
            if (Parsed && Parsed->LevelPath == Path)
            {
                Restore = *Parsed;
                Carried.reset();
            }
        }

        SetPuppetWorld(Coop && !Coop->IsHost());
        const std::expected<FLevelEnd, std::string> End = RunLevel(Window, Renderer, Archive, Path, Options.Start, Options.Cheats, Carried, DebugLevels, Panel ? &*Panel : nullptr,
            MenuArt ? &*MenuArt : nullptr, Session, Restore ? &*Restore : nullptr, Settings, Demo ? &*Demo : nullptr, bNewGame || Carried.has_value(), Demo ? nullptr : Coop.get());
        SetPuppetWorld(false);
        bNewGame = false;
        Restore.reset();
        Renderer.ReleaseSpriteSheets();
        // EngineRunLevel stops the player's weapon and motor, and LoopLevels brings the first tune back.
        if (GameAudio)
        {
            GameAudio->SetLevelZone({});
            GameAudio->StopLevelChannels();
            if (GameAudio->GetMusicTrack() > 1)
            {
                GameAudio->SwitchMusic(1);
            }
        }

        // --start places the player in the first level only.
        Options.Start.reset();
        // A demo always comes back to the menu.
        if (Demo && End && End->Kind != ELevelEnd::Quit)
        {
            Demo.reset();
            bMenu = MenuArt.has_value();
            Path = Options.LevelPath;
            Carried.reset();
            continue;
        }

        Demo.reset();
        if (!End)
        {
            std::fprintf(stderr, "%s\n", End.error().c_str());
            Result = 1;
            break;
        }

        if (End->Kind == ELevelEnd::Quit)
        {
            break;
        }

        // A co-op client goes where the host does: the level it changed to, or the next one it announces.
        if (Coop && !Coop->IsHost())
        {
            // A lost host, the client's End Game or its game over leaves the network game for the main menu.
            if (Coop->IsLost() || End->Kind == ELevelEnd::Menu)
            {
                Coop.reset();
                bNetworkAwake = false;
                bMenu = MenuArt.has_value();
                if (!bMenu)
                {
                    break;
                }

                continue;
            }

            if (End->Kind == ELevelEnd::Lift)
            {
                CoopPath = End->NextLevel;
            }

            continue;
        }

        // A host's game that ends for the menu ends the co-op game too, which takes its clients back to their menus.
        if (Coop && End->Kind != ELevelEnd::Lift && End->Kind != ELevelEnd::Restart)
        {
            Coop.reset();
            bNetworkAwake = false;
        }

        if (End->Kind == ELevelEnd::Lift)
        {
            Path = End->NextLevel;
        }
        else if (End->Kind == ELevelEnd::Restart && Session)
        {
            // SessionLoad mode 2 loads the default session.
            Path = Session->LevelPath;
            Carried.reset();
            Restore = Session;
        }
        else
        {
            bMenu = MenuArt.has_value();
            Path = Options.LevelPath;
            Carried.reset();
        }
    }

    Renderer.Shutdown();
    glfwDestroyWindow(Window);
    glfwTerminate();
    return Result;
}

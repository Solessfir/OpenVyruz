#include "Game/Settings.h"

#include "Pg/File.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iterator>
#include <ranges>
#include <span>
#include <utility>

// FUN_00401060: the names vzconf.txt gives the languages and voice types.
std::string_view LanguageKeyword(const uint32_t Language)
{
    constexpr uint32_t SecondLanguage = 2;
    return Language == SecondLanguage ? "French" : "English";
}

// A name that can be a session folder.
bool IsValidPlayerName(const std::string_view Name)
{
    return !Name.empty() && Name.find_first_of("\\/:*?\"<>|.") == std::string_view::npos;
}

// The port's default player name: the OS login name in place of the original's Jack, cut to what the name editor allows.
std::string LoginPlayerName()
{
#ifdef _WIN32
    constexpr const char* LoginVariable = "USERNAME";
#else
    constexpr const char* LoginVariable = "USER";
#endif
    const char* const Login = std::getenv(LoginVariable);
    const std::string Name = Login ? std::string(Login).substr(0, MaxPlayerNameLength) : std::string();
    return IsValidPlayerName(Name) ? Name : std::string("Player");
}

// ConfigLoad (0042f570) reads vzconf.txt from the game folder, else the archive's VZCONF.TXT. A line is a keyword, an optional '=' and a value; a flag is set when its value reads as a non-zero number (atoi).
// Keyboard-Settings, Mouse-Settings and Joypad-Settings start a device's bindings, each line an action keyword and its code and modifier.
FSettings LoadSettings(FResourceArchive& Archive, const std::filesystem::path& ConfigFolder)
{
    struct FDetailKey
    {
        std::string_view Name;
        bool FVideoDetails::* Field = nullptr;
        bool bInverted = false;
    };

    constexpr std::array DetailKeys{
        FDetailKey{ .Name = "shadow", .Field = &FVideoDetails::bShadows },
        FDetailKey{ .Name = "reactor-fx", .Field = &FVideoDetails::bReactorFx },
        FDetailKey{ .Name = "hud-green-info", .Field = &FVideoDetails::bGreenInfo },
        FDetailKey{ .Name = "translucent-panel", .Field = &FVideoDetails::bTranslucentPanel },
        FDetailKey{ .Name = "tv-borders", .Field = &FVideoDetails::bTvBorders },
        FDetailKey{ .Name = "gamma-fx", .Field = &FVideoDetails::bGammaFx },
        FDetailKey{ .Name = "low-details", .Field = &FVideoDetails::bLowDetails },
        FDetailKey{ .Name = "high-details", .Field = &FVideoDetails::bLowDetails, .bInverted = true },
    };

    struct FAudioSwitch
    {
        std::string_view Name;
        bool FAudioSettings::* Field = nullptr;
    };

    constexpr std::array AudioSwitches{
        FAudioSwitch{ .Name = "music", .Field = &FAudioSettings::bMusic },
        FAudioSwitch{ .Name = "sound-fx", .Field = &FAudioSettings::bSoundFx },
        FAudioSwitch{ .Name = "voices", .Field = &FAudioSettings::bVoices },
    };

    struct FAudioVolume
    {
        std::string_view Name;
        int FAudioSettings::* Field = nullptr;
    };

    constexpr std::array AudioVolumes{
        FAudioVolume{ .Name = "music-volume", .Field = &FAudioSettings::MusicVolume },
        FAudioVolume{ .Name = "sound-fx-volume", .Field = &FAudioSettings::SoundFxVolume },
        FAudioVolume{ .Name = "voices-volume", .Field = &FAudioSettings::VoicesVolume },
    };

    const auto Number = [](const std::string_view Value)
    {
        int Result = 0;
        std::from_chars(Value.data(), Value.data() + Value.size(), Result);
        return Result;
    };

    constexpr std::string_view Blanks = " \t\r";
    const auto Trim = [&](std::string_view Value)
    {
        Value.remove_prefix(std::min(Value.size(), Value.find_first_not_of(Blanks)));
        return Value.substr(0, Value.find_last_not_of(Blanks) + 1);
    };

    // "%d, %d, %d" and the like.
    const auto Numbers = [&](const std::string_view Value, const std::span<int32_t> Out)
    {
        size_t Count = 0;
        for (const auto Field : std::views::split(Value, ','))
        {
            const std::string_view Part = Trim(std::string_view(Field.begin(), Field.end()));
            if (Count < Out.size() && std::from_chars(Part.data(), Part.data() + Part.size(), Out[Count]).ec == std::errc{})
            {
                ++Count;
            }
        }

        return Count == Out.size();
    };

    const auto Lower = [](std::string_view Text)
    {
        std::string Result(Text);
        std::ranges::transform(Result, Result.begin(), [](const unsigned char Character) { return char(std::tolower(Character)); });
        return Result;
    };

    FSettings Settings{ .ConfigPath = ConfigFolder / "vzconf.txt", .PlayerName = LoginPlayerName() };
    const std::optional<std::vector<uint8_t>> DifficultyFile = Archive.Read("common\\difficulty.3dc");
    Settings.Difficulties = LoadDifficulties(DifficultyFile ? std::string_view(reinterpret_cast<const char*>(DifficultyFile->data()), DifficultyFile->size()) : std::string_view());
    Settings.DifficultyLevel = Settings.Difficulties.DefaultLevel;
    const std::optional<std::vector<uint8_t>> Config = Archive.Read("VZCONF.TXT");
    std::string Text = Config ? std::string(reinterpret_cast<const char*>(Config->data()), Config->size()) : std::string();
    std::error_code Error;
    bool bFolderConfig = false;
    for (const std::filesystem::directory_entry& Entry : std::filesystem::directory_iterator(ConfigFolder, Error))
    {
        constexpr std::uintmax_t MaxConfigBytes = 65536;
        if (Lower(Entry.path().filename().string()) == "vzconf.txt" && Entry.file_size(Error) <= MaxConfigBytes)
        {
            Settings.ConfigPath = Entry.path();
            bFolderConfig = true;
            std::ifstream File(Entry.path(), std::ios::binary);
            Text.assign(std::istreambuf_iterator<char>(File), std::istreambuf_iterator<char>());
        }
    }

    std::optional<EInputDevice> BindingDevice;
    for (const auto Part : std::views::split(std::string_view(Text), '\n'))
    {
        const std::string_view Row = Trim(std::string_view(Part.begin(), Part.end()));
        if (Row.empty() || Row.starts_with('#'))
        {
            continue;
        }

        constexpr std::string_view KeyEnd = " \t=";
        const std::string Key = Lower(Row.substr(0, Row.find_first_of(KeyEnd)));
        std::string_view Value = Trim(Row.substr(std::min(Row.size(), Row.find_first_of(KeyEnd))));

        if (Value.starts_with('='))
        {
            Value = Trim(Value.substr(1));
        }

        const bool bSet = Number(Value) != 0;
        if (Key == "session-name" && IsValidPlayerName(Value))
        {
            Settings.PlayerName = std::string(Value);
        }
        else if (int Level = 0; Key == "difficulty-level" && std::from_chars(Value.data(), Value.data() + Value.size(), Level).ec == std::errc{} && Level >= 0 &&
            Level < int(DifficultyLevelCount))
        {
            Settings.DifficultyLevel = size_t(Level);
        }
        else if (Key == "gamma")
        {
            Numbers(Value, Settings.Gamma);
        }
        else if (Key == "absolute-command")
        {
            Settings.bAbsolute = bSet;
        }
        else if (Key == "use-keyboard" || Key == "use-joystick" || Key == "use-mouse")
        {
            if (bSet)
            {
                Settings.Device = Key == "use-mouse" ? EInputDevice::Mouse : Key == "use-joystick" ? EInputDevice::Joypad : EInputDevice::Keyboard;
            }
        }
        else if (Key == "language" || Key == "voice-type")
        {
            constexpr uint32_t SecondLanguage = 2;
            (Key == "language" ? Settings.Language : Settings.Audio.VoiceType) = Lower(Value) == "french" ? SecondLanguage : 1;
        }
        else if (Key == "video-driver" || Key == "video-driver-device")
        {
            (Key == "video-driver" ? Settings.VideoDriver : Settings.VideoDevice) = std::string(Value);
        }
        else if (std::array<int32_t, 3> Mode{}; Key == "video-driver-device-mode" && Numbers(Value, Mode))
        {
            Settings.VideoMode = Mode;
        }
        else if (Key == "use-extended-movie-player")
        {
            Settings.bExtendedMoviePlayer = bSet;
        }
        else if (Key == "keyboard-settings" || Key == "mouse-settings" || Key == "joypad-settings")
        {
            BindingDevice = Key == "mouse-settings" ? EInputDevice::Mouse : Key == "joypad-settings" ? EInputDevice::Joypad : EInputDevice::Keyboard;
        }
        else if (const auto Detail = std::ranges::find(DetailKeys, Key, &FDetailKey::Name); Detail != DetailKeys.end())
        {
            Settings.Details.*Detail->Field = bSet != Detail->bInverted;
        }
        else if (const auto Switch = std::ranges::find(AudioSwitches, Key, &FAudioSwitch::Name); Switch != AudioSwitches.end())
        {
            Settings.Audio.*Switch->Field = bSet;
        }
        else if (const auto Volume = std::ranges::find(AudioVolumes, Key, &FAudioVolume::Name); Volume != AudioVolumes.end())
        {
            // ConfigLoad clamps the volumes to 0..0xffff.
            Settings.Audio.*Volume->Field = std::clamp(Number(Value), 0, Sound::MaxVolume);
        }
        else if (BindingDevice)
        {
            for (size_t Action = 1; Action < ActionCount; ++Action)
            {
                if (std::array<int32_t, 2> Binding{}; Key == ActionKeyword(Action) && Numbers(Value, Binding))
                {
                    Settings.Bindings.Bind(*BindingDevice, EAction(Action), { .Code = uint32_t(Binding[0]), .Modifier = uint32_t(Binding[1]) });
                }
            }
        }
    }

    // The archive's VZCONF.TXT starts in the absolute direction, where the mouse cannot steer; the port's mouse layout steers relative to the ship, so a fresh game starts relative.
    if (!bFolderConfig)
    {
        Settings.bAbsolute = false;
    }

    // The archive's VZCONF.TXT and every vzconf.txt the original writes before a rename name the player Jack.
    if (Settings.PlayerName == "Jack")
    {
        Settings.PlayerName = LoginPlayerName();
    }

    return Settings;
}

// ConfigSave at 004303f0, as the Options menu closes, in its order and layout; then the bindings that differ from a device's defaults (FUN_00430240).
void SaveSettings(const FSettings& Settings)
{
    std::string Text = "#\n# Vyruz configuration options.\n#\n\n# * Control\n#\n";
    const auto Line = [&](const std::string_view Key, const int Value) { Text += std::format("{}\t= {}\n", Key, Value); };
    const auto Triple = [&](const std::string_view Key, const std::array<int32_t, 3>& Values)
    {
        Text += std::format("{}\t = {}, {}, {}\n", Key, Values[0], Values[1], Values[2]);
    };

    Line("absolute-command", Settings.bAbsolute);
    Text += Settings.Device == EInputDevice::Mouse ? "use-mouse = 1\n" : Settings.Device == EInputDevice::Joypad ? "use-joystick = 1\n" : "use-keyboard = 1\n";
    Text += "\n# * Audio\n#\n";
    Line("music", Settings.Audio.bMusic);
    Line("sound-fx", Settings.Audio.bSoundFx);
    Line("voices", Settings.Audio.bVoices);
    Line("music-volume", Settings.Audio.MusicVolume);
    Line("sound-fx-volume", Settings.Audio.SoundFxVolume);
    Line("voices-volume", Settings.Audio.VoicesVolume);
    Text += "\n# * Video, Graphic display\n#\n";
    Line("shadow", Settings.Details.bShadows);
    Line("reactor-fx", Settings.Details.bReactorFx);
    Line("hud-green-info", Settings.Details.bGreenInfo);
    Line("translucent-panel", Settings.Details.bTranslucentPanel);
    Line("tv-borders", Settings.Details.bTvBorders);
    Line("low-details", Settings.Details.bLowDetails);
    Line("gamma-fx", Settings.Details.bGammaFx);
    Triple("gamma", Settings.Gamma);
    Text += std::format("video-driver\t= {}\nvideo-driver-device\t= {}\n", Settings.VideoDriver, Settings.VideoDevice);
    Triple("video-driver-device-mode", Settings.VideoMode);
    if (Settings.bExtendedMoviePlayer)
    {
        Line("use-extended-movie-player", *Settings.bExtendedMoviePlayer);
    }

    Line("difficulty-level", int(Settings.DifficultyLevel));
    Text += std::format("session-name\t= {}\nlanguage\t= {}\nvoice-type\t= {}\n", Settings.PlayerName, LanguageKeyword(Settings.Language),
        LanguageKeyword(Settings.Audio.VoiceType));
    for (const EInputDevice Device : { EInputDevice::Keyboard, EInputDevice::Mouse, EInputDevice::Joypad })
    {
        bool bHeader = false;
        for (size_t Action = 0; Action < ActionCount; ++Action)
        {
            const FBinding& Binding = Settings.Bindings.Table(Device)[Action];
            const FBinding& Default = FKeyBindings::DefaultTable(Device)[Action];
            if ((Binding.Code & BindingCodeMask) == (Default.Code & BindingCodeMask) && (Binding.Modifier & BindingCodeMask) == (Default.Modifier & BindingCodeMask))
            {
                continue;
            }

            if (!std::exchange(bHeader, true))
            {
                Text += std::format("{}\n", DeviceKeyword(Device));
            }

            Text += std::format("{}\t = {}, {}\n", ActionKeyword(Action), Binding.Code & BindingCodeMask, Binding.Modifier & BindingCodeMask);
        }
    }

    if (!WriteFileText(Settings.ConfigPath, Text))
    {
        std::fprintf(stderr, "Cannot write %s\n", Settings.ConfigPath.string().c_str());
    }
}

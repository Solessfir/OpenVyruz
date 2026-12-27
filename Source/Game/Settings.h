#pragma once

#include "Game/Audio.h"
#include "Game/Engine.h"
#include "Game/Input.h"
#include "Pg/ResourceArchive.h"
#include "Pg/Sound.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

// What ConfigLoad (0042f570) reads from vzconf.txt, the Options menus change and ConfigSave (004303f0) writes back.
struct FSettings
{
    const FDifficulty& Difficulty() const { return Difficulties.Levels[DifficultyLevel]; }
    // The port plays with every device at once from the keyboard's table, which binds keys and mouse buttons alike; the mouse and joypad tables only travel through vzconf.txt.
    const FBindingTable& Controls() const { return Bindings.Keyboard; }

    // The game folder's vzconf.txt, which ConfigSave writes.
    std::filesystem::path ConfigPath;
    std::filesystem::path Folder;
    // session-name: the session folder and the player's name, which the saving plots address.
    std::string PlayerName;
    // use-keyboard, use-joystick and use-mouse (session +0x165c), and absolute-command (option flag 1), which the original's mouse always has.
    // The original plays with one device; the port keeps the choice only to write it back, and steers with the sight whenever the mouse moves.
    EInputDevice Device = EInputDevice::Keyboard;
    bool bAbsolute = false;
    FKeyBindings Bindings = FKeyBindings::Defaults();
    FVideoDetails Details;
    FAudioSettings Audio;
    // gamma = red, green, blue (session +0x27d4): the user's gamma, which every ramp sits on.
    std::array<int32_t, 3> Gamma{};
    // difficulty-level (keyword 0x102, SetDifficulty at 004032c0) picks one of COMMON\DIFFICULTY.3DC's levels.
    FDifficultyTable Difficulties;
    size_t DifficultyLevel = 1;
    // language: 1 English, 2 the other language, which ConfigSave names French. The port prints English either way.
    uint32_t Language = 1;
    // The display lines, which the port keeps as read: the original's driver, device and mode.
    std::string VideoDriver;
    std::string VideoDevice;
    std::array<int32_t, 3> VideoMode{ 640, 480, 16 };
    // ConfigSave writes use-extended-movie-player only when the file had it (option flag 0x100 cleared).
    std::optional<bool> bExtendedMoviePlayer;
    // The Audio menu's sound format (session +0x1030, 0x2a0000 from VzRun): 16 or 8 bits, 22050 or 11025 Hz, stereo or mono. Never saved.
    Sound::FOutputFormat SoundFormat;
};

// The name editor's buffer holds 16 bytes with the caret and the terminator.
inline constexpr size_t MaxPlayerNameLength = 14;

std::string_view LanguageKeyword(uint32_t Language);
bool IsValidPlayerName(std::string_view Name);
std::string LoginPlayerName();
FSettings LoadSettings(FResourceArchive& Archive, const std::filesystem::path& ConfigFolder);
void SaveSettings(const FSettings& Settings);

#include "Game/LevelLoop.h"

#include "Game/Audio.h"
#include "Game/Collision.h"
#include "Game/Extras.h"
#include "Game/Input.h"
#include "Game/Language.h"
#include "Game/Level.h"
#include "Game/Loop.h"
#include "Game/Misc.h"
#include "Game/Score.h"
#include "Game/Verify.h"
#include "Pg/Font.h"
#include "Pg/Gaf.h"
#include "Pg/Sound.h"
#include "Platform/Window.h"
#include "Render/LevelScene.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <numbers>
#include <ranges>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
// A level object by its index, which stays valid while the object list grows.
struct FObjectHandle
{
    std::vector<FLevelObject>* Objects = nullptr;
    std::optional<size_t> Index;

    FLevelObject* operator->() const { return &(*Objects)[*Index]; }
    FLevelObject& operator*() const { return (*Objects)[*Index]; }
    explicit operator bool() const { return Index.has_value(); }
};

// The cash --infiniteMoney keeps the player at.
constexpr float CheatMoney = 999999.f;

}

// A cheat's switch for a command-line argument in any case, or null for any other argument.
bool FCheats::* CheatFlag(const std::string_view Argument)
{
    static constexpr std::pair<std::string_view, bool FCheats::*> Flags[] = {
        { "--godmode", &FCheats::bGodMode },
        { "--infiniteammo", &FCheats::bInfiniteAmmo },
        { "--allweapons", &FCheats::bAllWeapons },
        { "--allweapon", &FCheats::bAllWeapons },
        { "--infinitemoney", &FCheats::bInfiniteMoney },
    };

    std::string Lower(Argument);
    std::ranges::transform(Lower, Lower.begin(), [](const char Character) { return char(std::tolower(uint8_t(Character))); });
    const auto Found = std::ranges::find(Flags, std::string_view(Lower), &std::pair<std::string_view, bool FCheats::*>::first);
    return Found == std::end(Flags) ? nullptr : Found->second;
}

// --level's argument as a level path: a campaign number from 1, a LEVEL-ID such as 2.3, or a path such as cave\t2c1 as it is.
std::optional<std::string> LevelArgument(const std::string_view Text)
{
    if (!Text.empty() && std::ranges::all_of(Text, [](const char Character) { return std::isdigit(uint8_t(Character)) != 0; }))
    {
        size_t Number = 0;
        std::from_chars(Text.data(), Text.data() + Text.size(), Number);
        return Number >= 1 && Number <= CampaignLevels.size() ? std::optional<std::string>(CampaignLevels[Number - 1].second) : std::nullopt;
    }

    if (Text.find_first_of("\\/") != std::string_view::npos)
    {
        return std::string(Text);
    }

    const auto Found = std::ranges::find(CampaignLevels, Text, &std::pair<std::string_view, std::string_view>::first);
    return Found == CampaignLevels.end() ? std::nullopt : std::optional<std::string>(Found->second);
}

// The cheats' hold on the player after each step: full energy and shield so nothing can kill it, every stock it holds kept full, and the cash topped up.
void ApplyCheats(const FCheats& Cheats, FPlayerInventory& Inventory)
{
    if (Cheats.bGodMode)
    {
        Inventory.Energy = Inventory.EnergyMax;
        Inventory.Shield = Inventory.ShieldMax;
    }

    if (Cheats.bInfiniteAmmo)
    {
        for (FAmmoStock& Stock : Inventory.Ammo)
        {
            Stock.Count = Stock.Count > 0.f ? Stock.Max : Stock.Count;
        }
    }

    if (Cheats.bInfiniteMoney)
    {
        Inventory.Money = CheatMoney;
    }
}

// One level of LoopLevels: runs until the window closes, the player takes a lift (the next level's path, with the player in Carried), or a menu ends or restarts the level.
// A level loaded from a session takes its objects and the player's numbers from Restore; any other becomes the default session, in Session and on disk.
std::expected<FLevelEnd, std::string> RunLevel(GLFWwindow* const Window, FRenderer& Renderer, FResourceArchive& Archive, const std::string& LevelPath,
    const std::optional<std::pair<float, float>> Start, const FCheats& Cheats, std::optional<FCarriedPlayer>& Carried, const std::span<const std::string> DebugLevels,
    FPanel* const Panel, const FMenuArt* const MenuArt, std::optional<FSession>& Session, const FSession* const Restore, FSettings& Settings,
    const std::vector<FDemoRecord>* const Demo, const bool bShowPage)
{
    // SessionLoad (0042ba00) loads the session's .3do in place of the level's, which also sets the difficulty.
    const std::optional<std::string> SessionObjects = Restore ? ReadSessionObjects(*Restore) : std::nullopt;
    if (Restore && !SessionObjects)
    {
        return std::unexpected(std::format("Cannot read the session in {}", Restore->Folder.string()));
    }

    std::expected<FLevel, std::string> Level = LoadLevel(Archive, LevelPath, SessionObjects ? std::optional<std::string_view>(*SessionObjects) : std::nullopt);
    if (!Level)
    {
        return std::unexpected(std::format("Cannot load level: {}", Level.error()));
    }

    const std::vector<std::vector<size_t>> CarriedObjects = Restore ? ResolveCarriedObjects(*Level) : std::vector<std::vector<size_t>>{};
    if (Level->DifficultyLevel && *Level->DifficultyLevel >= 0 && *Level->DifficultyLevel < int(DifficultyLevelCount))
    {
        Settings.DifficultyLevel = size_t(*Level->DifficultyLevel);
    }

    const std::optional<size_t> PlayerFound = FindPlayerObject(*Level);
    // By index: dropped objects and mines grow the object list during the level, which would leave an iterator behind.
    const FObjectHandle PlayerObject{ .Objects = &Level->Objects, .Index = PlayerFound };
    // LoopLevels puts the carried player object where the new level's player starts; a session's player keeps the level's object.
    if (Carried && !Carried->Object.ClassName.empty() && PlayerObject)
    {
        const float X = PlayerObject->X;
        const float Y = PlayerObject->Y;
        *PlayerObject = Carried->Object;
        PlayerObject->X = X;
        PlayerObject->Y = Y;
    }

    // Level view: MAP_ layers drawn bottom-up with the placed objects.
    // The player drives with the original movement code; levels without a player fall back to scrolling with the arrow keys.
    struct FUploadBatchGuard
    {
        FRenderer& Renderer;
        explicit FUploadBatchGuard(FRenderer& InRenderer) : Renderer(InRenderer) { Renderer.BeginUploadBatch(); }
        ~FUploadBatchGuard() { Renderer.EndUploadBatch(); }
    };

    FPackedSheet PackedBlocks;
    std::thread PackBlocksThread([&] { PackedBlocks = FRenderer::PackSpriteSheet(Level->Blocks); });
    std::optional<FUploadBatchGuard> UploadBatch(std::in_place, Renderer);
    std::expected<FObjectSprites, std::string> Objects = CreateObjectSprites(Archive, Renderer, *Level);
    PackBlocksThread.join();
    if (!Objects)
    {
        return std::unexpected(Objects.error());
    }

    const FSpriteSheet Blocks = Renderer.UploadSpriteSheet(PackedBlocks);

    constexpr double ScrollSpeed = 600.0;
    const float MapWidth = float(Level->GridWidth * BlockWidth);
    const float MapHeight = float(Level->GridHeight * BlockHeight);
    std::optional<FMovementClass> PlayerClass;
    std::optional<FPlayerState> Player;
    std::optional<FTerrainCollision> Terrain;
    const uint32_t FramePeriod = DisplayFramePeriod();
    std::optional<FCombat> Combat;
    // Session +0x101c: the last step, which the draw pass plays again.
    uint32_t LastStepMilliseconds = 0;
    std::optional<uint32_t> PlayerHitClock;
    // The smaller side of the player's current frame, which AnimUpdateBounds makes the body's bounds.
    float PlayerSpriteSize = 0.f;
    std::vector<FObjectBody> Bodies = CreateObjectBodies(*Level);
    const size_t PlayerIndex = PlayerObject.Index.value_or(Level->Objects.size());
    std::vector<FPickup> Pickups = CreatePickups(*Level);
    std::vector<std::optional<FActorAnimation>> ActorAnimations = CreateActorAnimations(Bodies, *Level, *Objects);
    std::vector<FPlacedAnimation> PlacedAnimations = CreatePlacedAnimations(*Objects, *Level, ActorAnimations);
    std::expected<std::vector<FDoor>, std::string> Doors = CreateDoors(*Level, Archive, Bodies);
    if (!Doors)
    {
        std::fprintf(stderr, "Gates and lifts stay still: %s\n", Doors.error().c_str());
        Doors.emplace();
    }

    std::optional<std::string> NextLevel;
    // The panel's sheets, and one single-pixel frame per radar dot colour: PanelDrawRadar plots palette indices 0xf9 to 0xfc, which ColorMapInit (0046eb60) sets to red, green, yellow and blue from DAT_0051bff8.
    const FSpriteSheet PanelSheet = Panel ? Renderer.CreateSpriteSheet(Panel->GetBitmaps(EHudSheet::Panel)) : FSpriteSheet{};
    const FSpriteSheet VPanelSheet = Panel ? Renderer.CreateSpriteSheet(Panel->GetBitmaps(EHudSheet::VPanel)) : FSpriteSheet{};
    const FSpriteSheet BonusSheet = Panel ? Renderer.CreateSpriteSheet(Panel->GetBitmaps(EHudSheet::Bonus)) : FSpriteSheet{};
    const FSpriteSheet IconSheet = Panel ? Renderer.CreateSpriteSheet(Panel->GetBitmaps(EHudSheet::Icons)) : FSpriteSheet{};
    const FSpriteSheet SurpriseSheet = Panel ? Renderer.CreateSpriteSheet(Panel->GetBitmaps(EHudSheet::Surprise)) : FSpriteSheet{};
    // v-bonus.gaf's first animation, the arrow that shows where the terrain hides the player (EngineRunLevel at 0043fe86), and the blocks it looks through.
    const std::optional<Gaf::FAnimationFrame> HiddenArrow = [&]() -> std::optional<Gaf::FAnimationFrame>
    {
        constexpr std::string_view BonusGafPath = "common\\data\\extra\\v-bonus.gaf";
        const auto Bonus = LoadHudGaf(Archive, BonusGafPath);
        return Bonus && !Bonus->second.empty() && !Bonus->second.front().Frames.empty() ? std::optional(Bonus->second.front().Frames.front()) : std::nullopt;
    }();
    std::vector<bool> SeeThroughBlocks(Level->Blocks.size());
    std::ranges::transform(Level->Blocks, SeeThroughBlocks.begin(), [](const Gaf::FFrame& Block) { return std::ranges::find(Block.Pixels, Block.ColorKey) != Block.Pixels.end(); });
    FMessages Messages;
    constexpr std::array<uint16_t, 4> RadarColors = { 0x7c00, 0x03e0, 0x7fe0, 0x001f };
    std::vector<Gaf::FFrame> RadarPixels;
    for (const uint16_t Color : RadarColors)
    {
        RadarPixels.push_back({ .Width = 1, .Height = 1, .ColorKey = uint16_t(~Color & 0x7fff), .Pixels = { Color } });
    }

    const FSpriteSheet ColorSheet = Renderer.CreateSpriteSheet(RadarPixels);
    UploadBatch.reset();
    FPlayerInventory Inventory = Carried ? Carried->Inventory : PlayerObject ? CreateInventory(*PlayerObject) : FPlayerInventory{};
    // A carried or saved inventory takes the class's absorptions and weight from this level's player.
    if (Carried && PlayerObject)
    {
        FPlayerInventory Class = CreateInventory(*PlayerObject);
        Inventory.Absorptions = std::move(Class.Absorptions);
        Inventory.Weight = Class.Weight;
        Inventory.ShieldUpStep = Class.ShieldUpStep;
    }

    if (PlayerObject)
    {
        std::expected<FMovementClass, std::string> Class = ReadMovementClass(*PlayerObject);
        std::expected<FTerrainCollision, std::string> Collision = BuildTerrainCollision(*Level);
        if (Class && Collision)
        {
            PlayerClass = *Class;
            if (Start && !Carried)
            {
                PlayerObject->X = Start->first;
                PlayerObject->Y = Start->second;
            }

            Player = SpawnPlayer(*PlayerObject, *Class);
            // The carried player keeps its pose, speed and turn state; only its velocity is cleared.
            if (Carried)
            {
                const FPlayerState Arrival = *Player;
                *Player = Carried->State;
                Player->Position = Player->PreviousPosition = Arrival.Position;
                Player->Center = Arrival.Center;
                Player->Velocity = {};
            }

            Terrain = std::move(*Collision);
            if (std::expected<FCombat, std::string> Weapons = CreateCombat(*Level, *PlayerObject, Archive, Bodies, Demo != nullptr))
            {
                Combat = std::move(*Weapons);
                Combat->Details = Settings.Details;
                // EngineActivateObjects applies the difficulty (FUN_0043c4a0) to the player and every hunter as the level starts.
                ApplyDifficulty(Settings.Difficulty(), *Combat, Bodies, Inventory);
                ActivateGenerators(*Level, Bodies, { .State = *Player, .Radius = PlayerClass->Radius, .Inventory = Inventory, .ObjectIndex = PlayerIndex });
                // The carried player object brings its weapons, loaded first and in the same order, and the game clock runs on.
                if (Carried)
                {
                    Combat->Clock = Carried->Clock;
                    if (Carried->Weapon.Weapon < Combat->Weapons.size() && Carried->WeaponSlots.size() == Combat->PlayerSlotStates.size())
                    {
                        Combat->PlayerWeapon = Carried->Weapon;
                        Combat->PlayerSlot = Carried->WeaponSlot;
                        Combat->PlayerSlotStates = Carried->WeaponSlots;
                    }
                }

                // A session's last.txt: the game clock, the slot in hand, the score counts and the cash; the objects the player carries become its keys and surprise.
                if (Restore)
                {
                    Combat->Clock = Restore->Clock;
                    Inventory.Money = float(Restore->Money);
                    Inventory.Earned = float(Restore->Earned);
                    Inventory.Kills = Restore->Kills;
                    Inventory.ShotsHit = Restore->ShotsHit;
                    Inventory.ShotsMissed = Restore->ShotsMissed;
                    FMessages Unused;
                    if (Restore->WeaponSlot >= 1 && Restore->WeaponSlot <= Combat->PlayerSlotStates.size())
                    {
                        SelectPlayerWeapon(*Combat, Restore->WeaponSlot, Inventory, Unused);
                    }

                    for (const size_t Index : std::views::reverse(CarriedObjects[*PlayerObject.Index]))
                    {
                        const std::optional<FPickup> Pickup = CreatePickup(*Level, Index);
                        if (Pickup && Pickup->Key)
                        {
                            Inventory.Keys.push_back(*Pickup->Key);
                        }
                        else if (Pickup && Pickup->Surprise != ESurprise::None)
                        {
                            CarrySurprise(*Combat, Inventory, Pickup->Surprise, Level->Objects[Index], Unused);
                        }
                    }
                }

                // DemoStartPlayback at 00429110 starts the game clock at the first record's time.
                if (Demo)
                {
                    Combat->Clock = Demo->front().Time;
                }

                // --allWeapons fills every stock the player class has, as the Reload Weapons surprise does, so every weapon slot is armed.
                if (Cheats.bAllWeapons && !Demo)
                {
                    for (FAmmoStock& Stock : Inventory.Ammo)
                    {
                        Stock.Count = Stock.Max;
                    }
                }

                for (const FEffectClass& Effect : Combat->EffectClasses)
                {
                    if (!FindOrLoadSheet(*Objects, Archive, Renderer, Effect.GafPath))
                    {
                        std::fprintf(stderr, "Cannot decode FX GAF %s\n", Effect.GafPath.c_str());
                    }
                }

                for (const FDecorAnimation& Decor : Combat->DecorAnimations)
                {
                    FindOrLoadSheet(*Objects, Archive, Renderer, Decor.GafPath);
                }

                // Shots and the objects they leave behind are drawn from their classes like any object.
                std::vector<std::string> DrawnClasses;
                for (const FAmmoClass& Ammo : Combat->AmmoClasses)
                {
                    DrawnClasses.push_back(Ammo.Name);
                    for (const FCreateBlock& Create : Ammo.Creates)
                    {
                        DrawnClasses.push_back(Create.Name);
                    }
                }

                // And the trails of orbiting FX.
                for (const FEffectClass& Effect : Combat->EffectClasses)
                {
                    for (const FCreateBlock& Create : Effect.Creates)
                    {
                        DrawnClasses.push_back(Create.Name);
                    }
                }

                for (const std::string& ClassName : DrawnClasses)
                {
                    if (const auto Template = Level->ClassObjects.find(ClassName); Template != Level->ClassObjects.end())
                    {
                        for (const std::string& Path : { Template->second.GafPath, Template->second.ShadowGafPath })
                        {
                            if (!Path.empty() && !FindOrLoadSheet(*Objects, Archive, Renderer, Path))
                            {
                                std::fprintf(stderr, "Cannot decode GAF %s\n", Path.c_str());
                            }
                        }
                    }
                }
            }
            else
            {
                std::fprintf(stderr, "Player cannot fire: %s\n", Weapons.error().c_str());
            }
        }
        else
        {
            std::fprintf(stderr, "Player is not controllable: %s\n", !Class ? Class.error().c_str() : Collision.error().c_str());
        }
    }

    // SessionWrite (0042ad70): last.txt from the player's numbers and the level's objects as a .3do, the player's position and facing taken from its state.
    const auto CurrentSession = [&]
    {
        const FSession Written{
            .LevelPath = LevelPath,
            .LevelName = Level->Name,
            .Clock = Combat ? Combat->Clock : 0,
            .Energy = Inventory.Energy,
            .Shield = Inventory.Shield,
            .WeaponSlot = Combat ? Combat->PlayerSlot : 1,
            .DifficultyLevel = Settings.DifficultyLevel,
            .ShotsHit = Inventory.ShotsHit,
            .ShotsMissed = Inventory.ShotsMissed,
            .Kills = Inventory.Kills,
            .Earned = int(Inventory.Earned),
            .Money = int(Inventory.Money),
        };

        const FSessionPlayer Writer{
            .ObjectIndex = Player ? PlayerIndex : SIZE_MAX,
            .X = Player ? Player->Position.X : 0.f,
            .Y = Player ? Player->Position.Y : 0.f,
            .Direction = Player ? Player->Direction : 0,
            .Inventory = &Inventory,
            .State = Player ? &*Player : nullptr,
            .TurnTimeout = PlayerClass ? PlayerClass->TurnTimeout : 0,
        };

        return std::pair(Written, FormatSessionObjects(*Level, Bodies, *Doors, Writer, Settings.DifficultyLevel));
    };

    const auto WriteCurrentSession = [&](const bool bDefault, const std::pair<FSession, std::string>& Current, const std::span<const uint16_t> Thumbnail)
    {
        if (!WriteSession(Settings.Folder, bDefault, Current.first, Current.second, Thumbnail))
        {
            std::fprintf(stderr, "Cannot write a session in %s\n", Settings.Folder.string().c_str());
        }
    };

    // EngineRunLevel writes the default session as the level starts, unless the level came from a session.
    if (!Restore && !Demo)
    {
        const std::pair<FSession, std::string> Current = CurrentSession();
        WriteCurrentSession(true, Current, {});
        Session = Current.first;
        Session->Folder = DefaultSessionFolder(Settings.Folder);
    }

    // A saving plot's session waits for the frame after it, whose picture (FUN_0042b360) becomes the thumbnail.
    std::optional<std::pair<FSession, std::string>> PendingSave;
    // DAT_00522c58: the ramp Darken found, which its end puts back.
    bool bWasDark = false;
    std::optional<std::array<int32_t, 3>> DarkenRamp;

    // Session +0x1ff0: the map (action-map), whose picture is made once per level.
    bool bMapShown = false;
    std::optional<FSpriteSheet> MapSheet;
    // MapNeedsCash at 00435fe0.
    // Most of EngineReadActionKeys' lines last a second and stay queued five more.
    constexpr uint32_t VoiceDuration = 1000;
    constexpr uint32_t VoiceHold = 5000;
    const auto SayMapNeedsCash = [&]
    {
        constexpr int32_t TextX = -200;
        constexpr uint32_t LifeMilliseconds = 2000;
        constexpr uint32_t Font = 6;
        Messages.Add({
            .Text = Format("%s,\n   you need MORE Cash\n     to see the Map !", Settings.PlayerName),
            .X = float((int32_t(ScreenWidth) >> 1) + TextX),
            .Y = float(int32_t(ScreenHeight) >> 1),
            .LifeMilliseconds = LifeMilliseconds,
            .Font = Font,
        }, EMessagePlacement::Replace);
        QueueVoice(EVoice::NeedCash, 0, VoiceDuration, VoiceHold);
    };

    // MapToggleWithPanel at 0043b570: MapToggle (00436460) closes the map, or opens it for at least 21000 cash; the panel shows mode 1 under it.
    const auto ToggleMap = [&]
    {
        constexpr float MapCash = 21000.f;
        if (!bMapShown && Inventory.Money < MapCash)
        {
            SayMapNeedsCash();
            return;
        }

        bMapShown = !bMapShown;
        if (bMapShown && !MapSheet)
        {
            MapSheet = Renderer.CreateSpriteSheet({ RenderLevelMap(*Level) });
        }

        if (Panel)
        {
            Panel->ShowMap(bMapShown);
        }
    };

    // Each pass of PanelUpdate in modes 1 to 5 takes 30 cash for the open map, and closes it once the cash runs short, leaving the panel in mode 1.
    const auto PayForMap = [&]
    {
        constexpr int32_t MapCashPerPass = 30;
        if (!bMapShown || !Panel || Panel->GetMode() == 0)
        {
            return;
        }

        if (int32_t(Inventory.Money) < MapCashPerPass)
        {
            bMapShown = false;
            SayMapNeedsCash();
            return;
        }

        // PanelUpdate rings the till each time the cash drops past a multiple of 5000.
        constexpr int32_t TillStep = 5000;
        const int32_t Cash = int32_t(Inventory.Money);
        Inventory.Money -= float(MapCashPerPass);
        if (GameAudio && Cash / TillStep != (Cash - MapCashPerPass) / TillStep)
        {
            GameAudio->PlayMoney();
        }
    };

    // The game's end records its score, from the level's LEVEL-ID [ tower.level ], unless it was the demo.
    const auto ShowFinalScore = [&]
    {
        unsigned Tower = 0;
        unsigned LevelNumber = 0;
        if (!MenuArt || Demo || std::sscanf(Level->Id.c_str(), " %u.%u", &Tower, &LevelNumber) != 2)
        {
            return;
        }

        ShowScores(Window, Renderer, Archive, *MenuArt,
            MakeScore(Tower, LevelNumber, Inventory.Kills, int32_t(Inventory.Earned), Inventory.ShotsHit, Inventory.ShotsMissed, Combat ? Combat->Clock : 0,
                Settings.PlayerName));
    };

    const std::vector<FSavingPlot> SavingPlots = FindSavingPlots(*Level);
    // SessionLoad (0042ba00) in mode 0 leaves a count running, so the plot a saved session starts on does not save again until the player leaves it.
    // The original keeps the done bit from its last save; the port sets it, as after the save that wrote the session.
    // SessionLoad in mode 0, Load Game, starts the count on the plot the session was saved on.
    const bool bFromSavedSession = Restore && Restore->Folder.filename() != DefaultSessionFolder({}).filename();
    FSavingState Saving{ .bCounting = bFromSavedSession, .bDone = bFromSavedSession };
    // The level objects follow their bodies and the player after the steps; a session written during the steps needs them too.
    const auto SyncObjects = [&]
    {
        for (const FObjectBody& Body : Bodies)
        {
            FLevelObject& Object = Level->Objects[Body.ObjectIndex];
            Object.X = Body.State.Position.X;
            Object.Y = Body.State.Position.Y;
            // A turret turns its top; its base sprite stays fixed.
            if (Body.Turret)
            {
                Object.Direction = Body.Turret->Direction;
            }
            else if (Body.Actor)
            {
                Object.Direction = Body.State.Direction;
                Object.TopPose = Body.Actor->bTwoPieces ? Body.Actor->TopPose : 0;
            }
        }

        PlayerObject->X = Player->Position.X;
        PlayerObject->Y = Player->Position.Y;
        PlayerObject->Direction = (Player->Pose - 1) / (PlayerPoseCount / ObjectDirectionCount);
    };

    const auto CarriedNow = [&]
    {
        return FCarriedPlayer{
            .Object = *PlayerObject,
            .State = *Player,
            .Inventory = Inventory,
            .Weapon = Combat ? Combat->PlayerWeapon : FWeaponState{},
            .WeaponSlot = Combat ? Combat->PlayerSlot : 1,
            .WeaponSlots = Combat ? Combat->PlayerSlotStates : std::vector<FWeaponState>{},
            .Clock = Combat ? Combat->Clock : 1,
        };
    };

    std::optional<FMenuSheets> MenuSheets;
    // EngineReadActionKeys (0043b5c0) and InputActionPressed (0041d4c0) read the actions through the device's bindings (InputActionDown at 0041d650).
    const auto ActionDown = [&](const EAction Action) { return IsActionDown(Window, Settings.Controls(), Action) || IsGamepadActionDown(Action); };
    bool bEscapeDown = ActionDown(EAction::Menu);
    double CameraX = PlayerObject ? PlayerObject->X - ScreenWidth * 0.5 : 0.0;
    double CameraY = PlayerObject ? PlayerObject->Y - ScreenHeight * 0.5 : 0.0;
    std::printf("%s: %s, %zu objects, %zu sprite parts\n", LevelPath.c_str(), Level->Name.c_str(), Level->Objects.size(), Objects->Sprites.size());
    std::fflush(stdout);

    // The finale after a Final-object's death (FUN_00445dd0 with its timer DAT_00523820 and flash timer DAT_00523818): 4.5 seconds, flashing every quarter second until 2.5 are left, then fading out.
    constexpr int32_t FinaleMilliseconds = 0x1194;
    constexpr int32_t FinaleFadeMilliseconds = 0x9c4;
    constexpr int32_t FinaleFlashMilliseconds = 0xfa;
    bool bFinaleStarted = false;
    bool bShowNetworkFailure = false;
    // FUN_0041e5a0 after the game menu closes on a running level: five steps from black, 50 ms apart with Gamma FX and 25 ms with scanlines otherwise, while the game stands still.
    constexpr int MenuFadeSteps = 5;
    // A lift's level change fades out and the next level fades in, the same steps as the game menu's fade, which the original does not have (its level change shows the loading screen).
    // The arrival starts black; the departure counts its own steps and ends the level once the screen is black.
    int MenuFadeStep = Carried ? 0 : MenuFadeSteps;
    uint32_t MenuFadeTime = ClockMilliseconds();
    // The game menu's fade out leaves the ramp black with Gamma FX, and Retry Level starts the new level without a fade, so a level that does not fade in starts at the user's gamma.
    if (MenuFadeStep == MenuFadeSteps)
    {
        Renderer.ResetGamma();
    }

    std::optional<int> LiftFadeStep;
    int32_t FinaleTimer = 0;
    int32_t FinaleFlashTimer = 0;
    bool bFinaleFlash = false;
    // The class's Speed-max (object +0x1a4) and turn timeout, which the speed surprises and the speed toggle change.
    // A session's Turn-timeout is the player's own; high speed goes back to the class's.
    const float ClassSpeedMax = PlayerClass ? PlayerClass->SpeedMax : 0.f;
    std::string PlayerClassName = PlayerObject ? PlayerObject->ClassName : std::string();
    std::ranges::transform(PlayerClassName, PlayerClassName.begin(), [](const unsigned char Character) { return char(std::tolower(Character)); });
    const auto PlayerClassBlock = Level->Classes.find(PlayerClassName);
    const int ClassTurnTimeout = PlayerClassBlock != Level->Classes.end() ? int(ParseLevelFloat(PlayerClassBlock->second.Find("Turn-timeout")).value_or(0.f))
                                 : PlayerClass                           ? PlayerClass->TurnTimeout
                                                                         : 0;
    bool bSpeedKeyDown = ActionDown(EAction::ToggleSpeed);
    FRandom NoMiscRandom;
    const auto PanelValues = [&]
    {
        FPanelValues Values{
            .Shield = Inventory.Shield,
            .ShieldMax = Inventory.ShieldMax,
            .Energy = Inventory.Energy,
            .EnergyMax = Inventory.EnergyMax,
            .Money = Inventory.Money,
            .Kills = Inventory.Kills,
            .Enemies = CountEnemies(*Level, Bodies),
            .bBoost = PlayerClass && PlayerClass->SpeedMax != ClassSpeedMax,
            .bLocked = Combat && Combat->bPlayerLocked,
            .bSurprise = Inventory.Surprises.Active != ESurprise::None,
        };

        for (const FCarriedSurprise& Surprise : Inventory.Surprises.Carried)
        {
            if (Surprise.bStarted)
            {
                Values.SurpriseTimes.push_back(Surprise.Timeout);
            }
        }

        if (Player)
        {
            Values.Speed = Player->SpeedMagnitude;
            Values.Position = Player->Position;
        }

        if (Combat)
        {
            Values.TimeMilliseconds = Combat->Clock;
            Values.WeaponSlot = Combat->PlayerSlot;
            // The weapon in hand's ammo stock (object +0x248); an empty slot holds none.
            if (Combat->PlayerSlot >= 1 && Combat->PlayerSlot <= Combat->PlayerSlotStates.size() && Combat->PlayerWeapon.Weapon < Combat->Weapons.size())
            {
                const FAmmoStock* const Stock = PlayerSlotAmmo(*Combat, Inventory);
                Values.Ammo = Stock ? Stock->Count : 0.f;
            }
        }

        return Values;
    };

    FFrameClock Clock(FramePeriod);
    Clock.Poll(ClockMilliseconds());
    // Development aid: N starts the next level, wrapping to the first after the last, always without a carried player.
    bool bNextKeyDown = glfwGetKey(Window, GLFW_KEY_N) == GLFW_PRESS;
    bool bPaused = false;
    // FUN_00445580 at each level start: the level's <level>-<language>.txt, typed over the frozen level until fire or a key, then the level's name rising from the bottom.
    // Only the first level of each tower and the last level have one; a demo shows none.
    // The original shows it at every start of the level; the port only for a new game or a lift's arrival, not for a retry, a restart, a loaded game or a direct start.
    std::string PageText;
    if (!Demo && bShowPage)
    {
        if (const std::optional<std::vector<uint8_t>> File = Archive.Read(std::format("{}-{}.txt", LevelPath, TextSuffix())))
        {
            PageText = NameBoundKeys(std::string(File->begin(), File->end()), Settings.Bindings);
        }
    }

    size_t PageTyped = 0;
    FInputPress PageInput(Window);
    bool bPageFireDown = true;
    const auto AnnounceLevel = [&]
    {
        constexpr int32_t NameX = -100;
        constexpr float NameVelocityY = -1.f;
        constexpr uint32_t NameLifeMilliseconds = 5000;
        constexpr uint32_t NameFont = 5;
        constexpr uint32_t NameColor = 0xffe010;
        Messages.Add({
            .Text = Level->Name,
            .X = float((int32_t(ScreenWidth) >> 1) + NameX),
            .Y = float(ScreenHeight),
            .VelocityY = NameVelocityY,
            .LifeMilliseconds = NameLifeMilliseconds,
            .bTypewriter = true,
            .Gaf = EMessageGaf::Bonus,
            .Font = NameFont,
            .Color = { .Diffuse = NameColor },
        }, EMessagePlacement::Replace);
    };

    if (PageText.empty() && !Demo)
    {
        AnnounceLevel();
    }

    bool bPauseKeyDown = ActionDown(EAction::Pause);
    // The forward input of the last step, which a blocked motor answers with start-engine.wav, and the surprise whose tune plays.
    bool bThrustInput = false;
    bool bFireInput = false;
    ESurprise TuneSurprise = ESurprise::None;
    // The weapon switches already heard; the level's own first selection plays nothing.
    std::optional<uint32_t> HeardWeaponSwitches;
    // Session +0x2090: the shield alarm's repeat timer.
    int32_t ShieldAlarmTimer = 0;
    // EngineApplyDisplayAndCursor (0042f2d0) loads Data\Menu\cursor.gaf's sight (session +0x25b8) for the mouse; EngineRunLevel plays it by the last step and draws it at the mouse after everything else.
    // The original shows it only with the mouse as the device. The port plays with every device at once: moving the mouse hands the steering to the sight, as the original's mouse device steers,
    // and a turn key hands it back to the keys. The sight shows while the mouse steers and fades once the mouse has been still a while.
    const std::optional<FObjectGaf> SightGaf = LoadObjectGaf(Archive, "common\\data\\menu\\cursor.gaf");
    const Gaf::FAnimation* const Sight = SightGaf && !SightGaf->Animations.empty() ? &SightGaf->Animations.front() : nullptr;
    FAnimationPlayback SightPlayback = Sight ? StartAnimation(*Sight) : FAnimationPlayback{};
    std::optional<FSpriteSheet> SightSheet;
    // Session +0x1f9c: only InputReadDirection (0041d7e0), which reads the live mouse, moves the sight, so a demo's replayed input leaves it where it was.
    std::optional<std::pair<int32_t, int32_t>> SightPosition;
    bool bMouseSteers = false;
    std::optional<std::pair<int32_t, int32_t>> LastMouse;
    uint32_t MouseMovedAt = 0;
    // FUN_00403b70 loads Data\Menu\pause.gaf's first animation, which FUN_00403d70 centres on the screen in draw mode 7.
    const std::optional<FObjectGaf> PauseGaf = LoadObjectGaf(Archive, "common\\data\\menu\\pause.gaf");
    // EngineRunLevel shows Data\Extra\failed.gaf's skull when the player dies: animation 2 (its dark outline, mode 8) under animation 1, centred, until the game ends (FUN_004457f0).
    const std::optional<FObjectGaf> FailedGaf = LoadObjectGaf(Archive, "common\\data\\extra\\failed.gaf");
    std::optional<FSpriteSheet> FailedSheet;
    // A white pixel that the fade without Gamma FX stretches over rows.
    std::optional<FSpriteSheet> WhiteSheet;
    FDeathDrift DeathDrift;
    // When the eased death view last moved.
    std::optional<uint32_t> DeathCameraAt;
    // The presses since the death, which end the game early.
    std::optional<FInputPress> DeathInput;
    std::optional<FSpriteSheet> PauseSheet;
    // action-next-weapon, then action-weapon-1 to 9.
    constexpr size_t WeaponKeyCount = 10;
    // g_DemoReplayCursor.
    size_t DemoCursor = 0;
    // The original replays a recording made on a 60 Hz display, one record per step; a display of another rate would run steps without records.
    // So the port plays the recording's own steps as real time allows, then 10 ms steps once they run out.
    std::vector<bool> DemoFrameEnds;
    const std::vector<uint32_t> DemoSteps = Demo ? DemoStepLengths(*Demo, &DemoFrameEnds) : std::vector<uint32_t>();
    size_t DemoStep = 0;
    uint32_t DemoBudget = 0;
    bool bTabDown = ActionDown(EAction::CyclePanels);
    bool bMapKeyDown = ActionDown(EAction::Map);
    std::array<bool, WeaponKeyCount> WeaponKeysDown{};
    bool bPreviousWeaponDown = false;
    // The pad steers once touched, until the mouse moves; while it fires, its aim holds one target.
    bool bPadSteers = false;
    std::optional<size_t> AssistTarget;
    // The aim assist pulls the aim onto the hunter in view and in clear sight closest to it within about 35 degrees,
    // and holds it there while the aim stays within about 50 degrees of it.
    constexpr float AssistCos = 0.82f;
    constexpr float AssistKeepCos = 0.64f;
    // Object +0x170, which 3do::CreateObject starts at 50; ObjectDraw counts it up to 49 for a visible object and draws it opaque from there.
    constexpr int FullFade = 49;
    int PlayerFade = FullFade + 1;
    // Session +0x2270: Time Warp's animation from Data\Object\FX\time-warp.gaf (FUN_0041b830), which ObjectDraw plays on with each drawing of the player.
    uint32_t TimeWarpAge = 0;
    // Is-light objects (class +0x1c bit 0x80000000) stay lit through Darken.
    std::vector<bool> LightObjects(Level->Objects.size());
    for (size_t Index = 0; Index < Level->Objects.size(); ++Index)
    {
        LightObjects[Index] = ParseLevelFloat(Level->Objects[Index].Properties.Find("Is-light")).value_or(0.f) != 0.f;
    }

    std::optional<FObjectGaf> DarkZone;
    std::optional<FSpriteSheet> DarkSheet;
    const auto DrawDarkness = [&](const FPlayerState& Viewer, const int OriginX, const int OriginY)
    {
        constexpr int DarkWidth = 0x178;
        constexpr int DarkHeight = 0x135;
        // The window starts 8 pixels left and 16 up of centring on the player, inset by 2 on each side.
        constexpr int DarkShiftX = 8;
        constexpr int DarkShiftY = 16;
        constexpr int DarkInset = 2;
        const int Left = int(SpriteCoordinate(Viewer.Position.X)) - OriginX - DarkWidth / 2 - DarkShiftX + DarkInset;
        const int Top = int(SpriteCoordinate(Viewer.Position.Y)) - OriginY - DarkHeight / 2 - DarkShiftY + DarkInset;
        const int Right = Left + DarkWidth - 2 * DarkInset;
        const int Bottom = Top + DarkHeight - 2 * DarkInset;
        if (!WhiteSheet)
        {
            constexpr uint16_t White = 0x7fff;
            WhiteSheet = Renderer.CreateSpriteSheet({ Gaf::FFrame{ .Width = 1, .Height = 1, .Pixels = { White } } });
        }

        constexpr uint32_t Black = 0;
        const auto Fill = [&](const int X0, const int Y0, const int X1, const int Y1)
        {
            if (X1 > X0 && Y1 > Y0)
            {
                Renderer.DrawSprite(*WhiteSheet, 0, float(X0), float(Y0), false, false, ESpriteBlend::Opaque, float(X1 - X0), float(Y1 - Y0), UINT32_MAX, Black);
            }
        };

        const int Width = int(ScreenWidth);
        const int Height = int(ScreenHeight);
        Fill(0, 0, Width, std::max(Top, 0));
        Fill(0, std::min(Bottom, Height), Width, Height);
        Fill(0, std::max(Top, 0), std::max(Left, 0), std::min(Bottom, Height));
        Fill(std::min(Right, Width), std::max(Top, 0), Width, std::min(Bottom, Height));

        if (!DarkZone)
        {
            DarkZone = LoadObjectGaf(Archive, "common\\data\\object\\fx\\darkzone.gaf");
            if (DarkZone)
            {
                DarkSheet = Renderer.CreateSpriteSheet(DarkZone->Bitmaps);
            }
        }

        if (!DarkZone || !DarkSheet || DarkZone->Animations.empty() || DarkZone->Animations.front().Frames.empty() || DarkZone->Animations.front().Frames.front().BitmapIndex == 0)
        {
            return;
        }

        const Gaf::FAnimationFrame& Frame = DarkZone->Animations.front().Frames.front();
        const Gaf::FFrame& Bitmap = DarkZone->Bitmaps[Frame.BitmapIndex - 1];
        const float QuarterWidth = float(DarkWidth / 2);
        const float QuarterHeight = float(DarkHeight / 2);
        const float ScaleX = QuarterWidth / float(Bitmap.Width);
        const float ScaleY = QuarterHeight / float(Bitmap.Height);
        for (int Quarter = 0; Quarter < 4; ++Quarter)
        {
            const bool bRight = (Quarter & 1) != 0;
            const bool bLower = (Quarter & 2) != 0;
            // A mirrored sprite extends back from its anchor, so a mirrored quarter is anchored at its far edge.
            Renderer.DrawSprite(*DarkSheet, Frame.BitmapIndex - 1, float(Left) + (bRight ? 2.f * QuarterWidth : 0.f), float(Top) + (bLower ? 2.f * QuarterHeight : 0.f),
                bRight, bLower, FrameBlend(Frame), ScaleX, ScaleY);
        }
    };

    // The same counter for the other objects, by object index; invisible enemies fade to nothing, and ObjectActivate (0043c150) starts them there.
    std::vector<int> ObjectFades(Level->Objects.size(), FullFade + 1);
    for (const FObjectBody& Body : Bodies)
    {
        if (Body.bInvisible)
        {
            ObjectFades[Body.ObjectIndex] = 0;
        }
    }

    // Object +0xcc of the dead player: EngineUpdateObjects ends the game when it runs out.
    constexpr int32_t DeathMilliseconds = 10000;
    std::optional<int32_t> DeathTimer;
    // The inventory (session +0x20d0 bit 0x200) and help (bit 0x400) screens, which EngineRunLevel runs in place of a frame (FUN_00439b00, FUN_0043ab50).
    bool bInventoryPending = false;
    bool bHelpPending = false;
    bool bInventoryKeyDown = ActionDown(EAction::Inventory);
    bool bHelpKeyDown = ActionDown(EAction::Help);
    bool bPanelHelpKeyDown = ActionDown(EAction::PanelHelp);
    // Session +0x20d0 bit 0x800, the panel help, which EngineRunLevel clears as a level starts.
    bool bPanelHelp = false;
    struct FInfoArt
    {
        // Common\Data\Menu\v-inventory.gaf (FUN_00439a20, FUN_0043b3d0): its first animation's frame is the window's tile and its first font prints the rows.
        std::vector<Gaf::FFrame> Bitmaps;
        std::vector<uint32_t> BitmapWidths;
        Gaf::FAnimationFrame Tile;
        Font::FFont Font;
        FSpriteSheet Sheet;
        // v-bonus.gaf's animations 2 and 3: the arrows that show more rows above and below.
        std::array<Gaf::FAnimation, 2> Arrows;
    };

    std::optional<FInfoArt> InfoArt;
    const auto LoadInfoArt = [&]
    {
        constexpr std::string_view InfoPath = "common\\data\\menu\\v-inventory.gaf";
        constexpr std::string_view BonusPath = "common\\data\\extra\\v-bonus.gaf";
        constexpr size_t UpArrow = 1;
        constexpr size_t DownArrow = 2;
        // FUN_00439f90 prints in draw mode 7 (PgFontSetMode at 0044ceb0) whatever the font's own.
        constexpr uint32_t InfoTextDrawMode = 7;
        auto Gaf = LoadHudGaf(Archive, InfoPath);
        const std::optional<std::vector<Font::FFont>> Fonts = LoadGafFonts(Archive, InfoPath);
        const auto Bonus = LoadHudGaf(Archive, BonusPath);
        if (!Gaf || Gaf->second.empty() || Gaf->second.front().Frames.empty() || !Fonts || Fonts->empty() || !Bonus || Bonus->second.size() <= DownArrow)
        {
            return;
        }

        Font::FFont Font = Fonts->front();
        Font.DrawMode = InfoTextDrawMode;
        std::vector<uint32_t> Widths = BitmapWidthsOf(Gaf->first);
        FSpriteSheet Sheet = Renderer.CreateSpriteSheet(Gaf->first);
        InfoArt = FInfoArt{
            .Bitmaps = std::move(Gaf->first),
            .BitmapWidths = std::move(Widths),
            .Tile = Gaf->second.front().Frames.front(),
            .Font = std::move(Font),
            .Sheet = std::move(Sheet),
            .Arrows = { Bonus->second[UpArrow], Bonus->second[DownArrow] },
        };
    };

    // The last frame shown, which the screens keep under their window (FUN_0044f6d0).
    std::optional<FSpriteSheet> BackdropSheet;
    const auto RunInfoScreen = [&](const bool bHelp, const std::optional<std::vector<uint16_t>>& Backdrop)
    {
        if (!InfoArt)
        {
            LoadInfoArt();
        }

        // FUN_00439f90 and FUN_0043afc0 close the screen without their art ("Help: Invalid black square.").
        if (!Panel || !InfoArt || InfoArt->Tile.BitmapIndex == 0 || InfoArt->Tile.BitmapIndex > InfoArt->Bitmaps.size())
        {
            return;
        }

        // FUN_00439ec0's tile: its bitmap's size. The window holds as many whole tiles as fit with one to spare, centred, and a row every 40 pixels.
        const Gaf::FAnimationFrame& Tile = InfoArt->Tile;
        const int32_t TileWidth = int32_t(InfoArt->Bitmaps[Tile.BitmapIndex - 1].Width);
        const int32_t TileHeight = int32_t(InfoArt->Bitmaps[Tile.BitmapIndex - 1].Height);
        if (TileWidth == 0 || TileHeight == 0)
        {
            return;
        }

        const int32_t ViewWidth = int32_t(ScreenWidth);
        const int32_t ViewHeight = int32_t(ScreenHeight);
        const int32_t Width = (ViewWidth - TileWidth) / TileWidth * TileWidth;
        const int32_t Height = (ViewHeight - TileHeight) / TileHeight * TileHeight;
        const int32_t Left = (ViewWidth - Width) >> 1;
        const int32_t Top = (ViewHeight - Height) >> 1;
        const int32_t VisibleRows = Height / InfoRowHeight;
        // A row's icon stands 32 pixels in and 8 down, its text 50 pixels further in.
        constexpr int32_t RowX = 0x20;
        constexpr int32_t IconDropY = 8;
        constexpr int32_t TextX = 0x32;
        const bool bBackdrop = Backdrop && Backdrop->size() == size_t(ViewWidth) * size_t(ViewHeight);
        if (bBackdrop)
        {
            if (!BackdropSheet)
            {
                BackdropSheet = Renderer.CreateVideoSheet(uint32_t(ViewWidth), uint32_t(ViewHeight));
            }

            constexpr uint32_t ChannelMask = 0x1f;
            constexpr uint32_t OpaqueAlpha = 0xff000000;
            const auto Expand = [](const uint32_t Channel) { return Channel << 3 | Channel >> 2; };
            std::vector<uint32_t> Rgba(Backdrop->size());
            std::ranges::transform(*Backdrop, Rgba.begin(), [&](const uint16_t Pixel)
            {
                return Expand(uint32_t(Pixel) >> 10 & ChannelMask) | Expand(uint32_t(Pixel) >> 5 & ChannelMask) << 8 | Expand(uint32_t(Pixel) & ChannelMask) << 16 | OpaqueAlpha;
            });

            Renderer.UpdateVideoSheet(*BackdropSheet, Rgba);
        }

        if (!WhiteSheet)
        {
            constexpr uint16_t White = 0x7fff;
            WhiteSheet = Renderer.CreateSpriteSheet({ Gaf::FFrame{ .Width = 1, .Height = 1, .Pixels = { White } } });
        }

        int32_t Scroll = 0;
        // What the last list returned, which bounds the scroll and shows the lower arrow.
        int32_t Count = 0;
        bool bOpen = true;
        const auto LayOut = [&]
        {
            if (!bOpen)
            {
                return FInfoLayout{};
            }

            if (bHelp)
            {
                return LayoutHelp(Settings.Controls(), Scroll, VisibleRows, Top);
            }

            std::array<FInventoryWeapon, InfoWeaponSlots> Weapons;
            for (size_t Slot = 1; Combat && Slot <= InfoWeaponSlots; ++Slot)
            {
                if (const FAmmoStock* const Stock = SlotAmmo(*Combat, Slot, Inventory))
                {
                    Weapons[Slot - 1] = {
                        .Name = Combat->Weapons[Combat->PlayerWeapons[Slot - 1]].ClassName,
                        .Count = int32_t(Stock->Count),
                        .Max = int32_t(Stock->Max),
                        .bBound = true,
                    };
                }
            }

            FInfoLayout Layout = LayoutInventory(Inventory.Keys, Weapons, Scroll, VisibleRows, Top);
            if (Layout.bWalkedWeapons && Combat)
            {
                ClearLastShots(*Combat);
            }

            return Layout;
        };

        // A carried item's icon is its object's animation (object +0x188), which only the screen plays now, or the still frame it was placed with.
        const auto FindPlaced = [&](const size_t ObjectIndex) { return std::ranges::find(PlacedAnimations, ObjectIndex, &FPlacedAnimation::ObjectIndex); };
        const auto ItemIcon = [&](const size_t ObjectIndex) -> std::optional<std::pair<size_t, Gaf::FAnimationFrame>>
        {
            if (const auto Placed = FindPlaced(ObjectIndex); Placed != PlacedAnimations.end())
            {
                const Gaf::FAnimation& Animation = Objects->Animations[Placed->SheetIndex][Placed->Animation];
                const uint32_t Frame = Placed->Playback.bEnded ? 0 : Placed->Playback.Frame;
                return Frame >= 1 && Frame <= Animation.Frames.size() ? std::optional(std::pair(Placed->SheetIndex, Animation.Frames[Frame - 1])) : std::nullopt;
            }

            const auto Sprite = std::ranges::find_if(Objects->Sprites, [&](const FObjectSprite& Part) { return Part.ObjectIndex == ObjectIndex && !Part.bShadow; });
            return Sprite != Objects->Sprites.end() ? std::optional(std::pair(Sprite->SheetIndex, Sprite->Frame)) : std::nullopt;
        };

        // FUN_0043a8a0 and FUN_0043b2f0: Escape, Space or Return held, or the screen's action pressed again, closes it; Up or Down held scrolls a row.
        constexpr uint32_t EscapeCode = 0x01;
        constexpr uint32_t SpaceCode = 0x20;
        constexpr uint32_t ReturnCode = 0x21;
        constexpr uint32_t UpCode = 0xc8;
        constexpr uint32_t DownCode = 0xd0;
        const EAction Action = bHelp ? EAction::Help : EAction::Inventory;
        bool bActionDown = true;
        bool bActionPressed = false;
        const auto ReadKeys = [&]
        {
            if (IsCodeDown(Window, EscapeCode) || IsCodeDown(Window, SpaceCode) || IsCodeDown(Window, ReturnCode) || std::exchange(bActionPressed, false))
            {
                bOpen = false;
                return true;
            }

            if (IsCodeDown(Window, UpCode))
            {
                Scroll -= Scroll > 0 ? 1 : 0;
                return true;
            }

            if (IsCodeDown(Window, DownCode))
            {
                Scroll += Scroll < Count - VisibleRows ? 1 : 0;
                return true;
            }

            return false;
        };

        // The keys are read 100 ms after opening, then 100 ms after each key that did something.
        constexpr int32_t RepeatMilliseconds = 100;
        int32_t RepeatTimer = RepeatMilliseconds;
        std::array<FAnimationPlayback, 2> Arrows{ StartAnimation(InfoArt->Arrows[0]), StartAnimation(InfoArt->Arrows[1]) };
        FFrameClock ScreenClock(FramePeriod);
        ScreenClock.Poll(ClockMilliseconds());
        // The frame that closes the screen still shows its window, empty.
        while (!glfwWindowShouldClose(Window))
        {
            PollEvents(Window);
            const bool bActionNow = ActionDown(Action);
            bActionPressed = bActionPressed || (bActionNow && !bActionDown);
            bActionDown = bActionNow;
            uint32_t Remaining = ScreenClock.Poll(ClockMilliseconds());
            while (Remaining != 0)
            {
                const uint32_t Before = Remaining;
                const uint32_t Step = NextGameStep(Remaining, FramePeriod, false);
                if (GameAudio)
                {
                    GameAudio->UpdateVoices();
                }

                if (RepeatTimer < 1)
                {
                    RepeatTimer = ReadKeys() ? RepeatMilliseconds : RepeatTimer;
                }
                else
                {
                    // The inventory counts down by the time still to step, the help screen by the step.
                    RepeatTimer -= int32_t(bHelp ? Step : Before);
                }

                // The update pass plays the icons of the rows below the scroll and the arrows.
                const FInfoLayout Layout = LayOut();
                Count = Layout.Count;
                for (const FInfoRow& Row : Layout.Rows)
                {
                    if (Row.Icon == EInfoIcon::Weapon)
                    {
                        Panel->StepIcon(Row.IconIndex, int32_t(Step));
                    }
                    else if (const auto Placed = Row.Icon == EInfoIcon::Item ? FindPlaced(Row.IconIndex) : PlacedAnimations.end(); Placed != PlacedAnimations.end())
                    {
                        UpdateAnimation(Placed->Playback, Objects->Animations[Placed->SheetIndex][Placed->Animation], int32_t(Step));
                    }
                }

                for (size_t Arrow = 0; Arrow < Arrows.size(); ++Arrow)
                {
                    UpdateAnimation(Arrows[Arrow], InfoArt->Arrows[Arrow], int32_t(Step));
                }
            }

            if (!Renderer.BeginFrame())
            {
                glfwWaitEventsTimeout(0.1);
                continue;
            }

            if (bBackdrop)
            {
                Renderer.DrawSprite(*BackdropSheet, 0, 0.f, 0.f);
            }

            // FUN_0043a980: the tiles in draw mode 13, whose specular 0xc8c8c8 (DAT_00516fd0) darkens what lies under each opaque pixel to 0x37/0xff of it,
            // then the window's edges in mode 10, adding blue 100 (DAT_00516fd4) along the top and left and 50 along the bottom and right.
            constexpr uint32_t TileShade = 0xc8c8c8;
            constexpr uint32_t BrightEdge = 100;
            constexpr uint32_t DimEdge = 50;
            constexpr uint32_t NoDiffuse = 0;
            for (int32_t Y = Top; Y + TileHeight <= Top + Height; Y += TileHeight)
            {
                for (int32_t X = Left; X + TileWidth <= Left + Width; X += TileWidth)
                {
                    Renderer.DrawSprite(InfoArt->Sheet, Tile.BitmapIndex - 1, float(X + Tile.OffsetX), float(Y + Tile.OffsetY), false, false, ESpriteBlend::InverseSourceColor, 1.f,
                        1.f, UINT32_MAX, NoDiffuse, TileShade);
                }
            }

            const auto Edge = [&](const int32_t X, const int32_t Y, const int32_t EdgeWidth, const int32_t EdgeHeight, const uint32_t Blue)
            {
                Renderer.DrawSprite(*WhiteSheet, 0, float(X), float(Y), false, false, ESpriteBlend::Additive, float(EdgeWidth), float(EdgeHeight), UINT32_MAX, NoDiffuse, Blue);
            };

            Edge(Left, Top, Width, 1, BrightEdge);
            Edge(Left, Top + 1, 1, Height - 1, BrightEdge);
            Edge(Left + 1, Top + Height - 1, Width - 1, 1, DimEdge);
            Edge(Left + Width - 1, Top + 1, 1, Height - 2, DimEdge);

            // The draw pass: each shown row's icon, then its text.
            const FInfoLayout Layout = LayOut();
            Count = Layout.Count;
            std::vector<FHudSprite> Glyphs;
            for (const FInfoRow& Row : Layout.Rows)
            {
                if (!Row.bDrawn)
                {
                    continue;
                }

                const float IconX = float(Left + RowX);
                const float IconY = float(Row.Y + IconDropY);
                if (const std::optional<FHudSprite> Icon = Row.Icon == EInfoIcon::Weapon ? Panel->DrawIcon(Row.IconIndex, IconX, IconY) : std::nullopt)
                {
                    DrawHudSprite(Renderer, IconSheet, *Icon);
                }
                else if (const auto Item = Row.Icon == EInfoIcon::Item ? ItemIcon(Row.IconIndex) : std::nullopt)
                {
                    DrawHudSprite(Renderer, Objects->Sheets[Item->first], { .Frame = Item->second, .X = IconX, .Y = IconY });
                }

                Glyphs.clear();
                AppendText(Glyphs, EHudSheet::Panel, InfoArt->Font, InfoArt->Bitmaps, InfoArt->BitmapWidths, Left + RowX + TextX, Row.Y, Row.Text);
                for (const FHudSprite& Glyph : Glyphs)
                {
                    DrawHudSprite(Renderer, InfoArt->Sheet, Glyph);
                }
            }

            // The arrows, 16 pixels in from the window's right and from its top or bottom.
            constexpr int32_t ArrowInset = 16;
            const auto DrawArrow = [&](const size_t Arrow, const int32_t Y)
            {
                const uint32_t Frame = Arrows[Arrow].bEnded ? 0 : Arrows[Arrow].Frame;
                if (Frame >= 1 && Frame <= InfoArt->Arrows[Arrow].Frames.size())
                {
                    DrawHudSprite(Renderer, BonusSheet, { .Frame = InfoArt->Arrows[Arrow].Frames[Frame - 1], .X = float(Left + Width - ArrowInset), .Y = float(Y) });
                }
            };

            if (Scroll > 0)
            {
                DrawArrow(0, Top + ArrowInset);
            }

            if (Scroll < Count - VisibleRows)
            {
                DrawArrow(1, Top + Height - ArrowInset);
            }

            Renderer.EndFrame();
            if (!bOpen)
            {
                break;
            }
        }
    };

    const auto Current = std::ranges::find(DebugLevels, LevelPath);
    const size_t CurrentIndex = Current == DebugLevels.end() ? DebugLevels.size() : size_t(Current - DebugLevels.begin());
    while (!glfwWindowShouldClose(Window))
    {
        PollEvents(Window);
        // EnginePause (0043b8d0): action-pause (P) closes an open map, or freezes the game (session +0x20 bit 0x1000000) under pause.gaf until P again; meanwhile only P is read and the clock's time is dropped.
        const bool bPausePressed = ActionDown(EAction::Pause) && !bPauseKeyDown;
        bPauseKeyDown = ActionDown(EAction::Pause);
        if (bPausePressed && Player && !Demo && !bFinaleStarted)
        {
            QueueVoice(EVoice::Pause, 0, VoiceDuration, VoiceHold);
            if (bMapShown)
            {
                ToggleMap();
            }
            else
            {
                bPaused = !bPaused;
            }
        }

        // FUN_004282a0 types one character per frame; fire while typing ends the page at once, and once typed, fire or any key does.
        if (!PageText.empty())
        {
            const bool bAnyPressed = PageInput.Poll();
            const bool bFireDown = ActionDown(EAction::Fire);
            const bool bFirePressed = bFireDown && !bPageFireDown;
            bPageFireDown = bFireDown;
            if (bFirePressed || (PageTyped >= PageText.size() && bAnyPressed))
            {
                PageText.clear();
                AnnounceLevel();
            }
            else if (PageTyped < PageText.size())
            {
                ++PageTyped;
            }
        }

        if (!bPaused && PageText.empty())
        {
            // action-menu, Escape (EngineEscape at 00445b40), opens the game menu, or ends the game at once for a dead player; the menu's steps do not count as game time.
            const bool bEscapePressed = ActionDown(EAction::Menu) && !bEscapeDown;
            bEscapeDown = ActionDown(EAction::Menu);
            // A playing demo ends on Escape (EngineRunLevel checks the key before DemoReplayStep).
            if (bEscapePressed && Demo)
            {
                return FLevelEnd{ .Kind = ELevelEnd::Menu };
            }

            // The original ends the dead player's game early only on Escape; the port on any fresh press, a pad button included.
            if (DeathTimer && !DeathInput)
            {
                DeathInput.emplace(Window);
            }

            const bool bDeathSkipped = DeathTimer && DeathInput && DeathInput->Poll();
            if (bEscapePressed && bMapShown)
            {
                ToggleMap();
            }
            else if ((bEscapePressed || bDeathSkipped) && DeathTimer)
            {
                *DeathTimer = 0;
            }
            else if (bEscapePressed && MenuArt && !bFinaleStarted)
            {
                if (!MenuSheets)
                {
                    MenuSheets = CreateMenuSheets(Renderer, *MenuArt);
                }

                // EngineReadActionKeys says Menu, at once, while the player lives.
                if (Player && Inventory.Energy > 0.f && QueueVoice(EVoice::Menu, 0, VoiceDuration, 2000) && GameAudio)
                {
                    GameAudio->UpdateVoices();
                }

                FRandom MenuRandom;
                const std::optional<ELevelEnd> End = RunGameMenu(Window, Renderer, *MenuArt, *MenuSheets, Combat ? Combat->Random : MenuRandom, Settings);
                // MenuGame fades its backdrop out however it closes, with fade.wav unless the game ends, and only a resumed game fades back in.
                if (End != ELevelEnd::Quit)
                {
                    FadeMenuBackdrop(Window, Renderer, *MenuArt, *MenuSheets, Settings.Details.bGammaFx, !End);
                }

                if (End)
                {
                    return FLevelEnd{ .Kind = *End };
                }

                // EngineApplyDisplayAndCursor (0042f2d0) takes what Options changed.
                if (Panel)
                {
                    Panel->SetDetails(Settings.Details);
                }

                if (Combat)
                {
                    Combat->Details = Settings.Details;
                }

                // The fade back in (FUN_0041e5a0) centres the pans again.
                if (GameAudio)
                {
                    GameAudio->Apply(Settings.Audio);
                    GameAudio->CenterPans();
                }

                // The mouse moved over the menu, which steers nothing.
                LastMouse.reset();

                // Then FUN_0041e5a0 fades the level in, without a sound.
                MenuFadeStep = 0;
                MenuFadeTime = ClockMilliseconds();

                bEscapeDown = ActionDown(EAction::Menu);
                Clock = FFrameClock(FramePeriod);
                Clock.Poll(ClockMilliseconds());
            }

            const bool bNextPressed = glfwGetKey(Window, GLFW_KEY_N) == GLFW_PRESS && !bNextKeyDown;
            bNextKeyDown = glfwGetKey(Window, GLFW_KEY_N) == GLFW_PRESS;
            if (bNextPressed && !DebugLevels.empty())
            {
                const size_t Next = (CurrentIndex + 1) % DebugLevels.size();
                std::printf("Debug: level %zu of %zu\n", Next + 1, DebugLevels.size());
                Carried.reset();
                return FLevelEnd{ .Kind = ELevelEnd::Lift, .NextLevel = DebugLevels[Next] };
            }

            // EngineReadActionKeys (0043b5c0): action-next-weapon, action-weapon-1 to 9 (FUN_0043bad0 skips the slot in hand), action-cycle-panels (Left Shift stepping back) and action-map.
            const bool bTabPressed = ActionDown(EAction::CyclePanels) && !bTabDown;
            bTabDown = ActionDown(EAction::CyclePanels);
            if (bTabPressed && Panel && !Demo && !bFinaleStarted)
            {
                Panel->CyclePanels(glfwGetKey(Window, GLFW_KEY_LEFT_SHIFT) == GLFW_PRESS);
            }

            // action-toggle-hilo-speed (Page Down by default), FUN_0043b830: at the class's Speed-max or more the player's drops to a third of it and turns 1.5 times slower ("low speed"); otherwise both return to the class's ("high speed").
            const bool bSpeedPressed = ActionDown(EAction::ToggleSpeed) && !bSpeedKeyDown;
            bSpeedKeyDown = ActionDown(EAction::ToggleSpeed);
            if (bSpeedPressed && Player && PlayerClass && !Demo && !bFinaleStarted)
            {
                constexpr float LowSpeedScale = 1.f / 3.f;
                constexpr double LowSpeedTurnScale = 1.5f;
                constexpr uint32_t SpeedVoiceDuration = 1000;
                constexpr uint32_t SpeedVoiceHold = 2000;
                if (PlayerClass->SpeedMax >= ClassSpeedMax)
                {
                    PlayerClass->SpeedMax = ClassSpeedMax * LowSpeedScale;
                    PlayerClass->TurnTimeout = TruncateLow(double(PlayerClass->TurnTimeout) * LowSpeedTurnScale);
                    QueueVoice(EVoice::LowSpeed, 0, SpeedVoiceDuration, SpeedVoiceHold);
                }
                else
                {
                    PlayerClass->SpeedMax = ClassSpeedMax;
                    PlayerClass->TurnTimeout = ClassTurnTimeout;
                    QueueVoice(EVoice::HighSpeed, 0, SpeedVoiceDuration, SpeedVoiceHold);
                }
            }

            const bool bMapPressed = ActionDown(EAction::Map) && !bMapKeyDown;
            bMapKeyDown = ActionDown(EAction::Map);
            if (bMapPressed && Player && !Demo && !bFinaleStarted)
            {
                ToggleMap();
                QueueVoice(EVoice::Map, 0, VoiceDuration, VoiceHold);
            }

            // EngineReadActionKeys: action-help (F1) sets session +0x20d0 bit 0x400 and says Help, action-panel-help (F2) flips bit 0x800 and says Help as it sets it, and action-inventory (I) sets bit 0x200 and says Inventory.
            const bool bHelpPressed = ActionDown(EAction::Help) && !bHelpKeyDown;
            bHelpKeyDown = ActionDown(EAction::Help);
            const bool bPanelHelpPressed = ActionDown(EAction::PanelHelp) && !bPanelHelpKeyDown;
            bPanelHelpKeyDown = ActionDown(EAction::PanelHelp);
            const bool bInventoryPressed = ActionDown(EAction::Inventory) && !bInventoryKeyDown;
            bInventoryKeyDown = ActionDown(EAction::Inventory);
            if (Player && !Demo && !bFinaleStarted)
            {
                constexpr uint32_t InventoryVoiceHold = 2000;
                if (bHelpPressed)
                {
                    bHelpPending = true;
                    QueueVoice(EVoice::Help, 0, VoiceDuration, VoiceHold);
                }

                bPanelHelp = bPanelHelp != bPanelHelpPressed;
                if (bPanelHelpPressed && bPanelHelp)
                {
                    QueueVoice(EVoice::Help, 0, VoiceDuration, VoiceHold);
                }

                if (bInventoryPressed)
                {
                    bInventoryPending = true;
                    QueueVoice(EVoice::Inventory, 0, VoiceDuration, InventoryVoiceHold);
                }
            }

            std::array<bool, WeaponKeyCount> WeaponKeysNow{};
            WeaponKeysNow[0] = ActionDown(EAction::NextWeapon);
            for (size_t Slot = 1; Slot < WeaponKeyCount; ++Slot)
            {
                WeaponKeysNow[Slot] = ActionDown(EAction(size_t(EAction::Weapon1) + Slot - 1));
            }

            if (Combat && !Demo)
            {
                if (WeaponKeysNow[0] && !WeaponKeysDown[0])
                {
                    SelectPlayerWeapon(*Combat, NextPlayerWeaponSlot(*Combat, Inventory), Inventory, Messages);
                }

                for (size_t Slot = 1; Slot < WeaponKeysNow.size(); ++Slot)
                {
                    if (WeaponKeysNow[Slot] && !WeaponKeysDown[Slot] && Combat->PlayerSlot != Slot && !bFinaleStarted)
                    {
                        SelectPlayerWeapon(*Combat, Slot, Inventory, Messages);
                    }
                }

                // The pad's LB steps back through the weapons, which the original cannot.
                if (IsGamepadPreviousWeaponDown() && !bPreviousWeaponDown)
                {
                    SelectPlayerWeapon(*Combat, PreviousPlayerWeaponSlot(*Combat, Inventory), Inventory, Messages);
                }
            }

            bPreviousWeaponDown = IsGamepadPreviousWeaponDown();
            WeaponKeysDown = WeaponKeysNow;
        }

        uint32_t RemainingMilliseconds = Clock.Poll(ClockMilliseconds());
        if (bPaused || !PageText.empty() || MenuFadeStep < MenuFadeSteps || LiftFadeStep)
        {
            RemainingMilliseconds = 0;
        }

        if (DemoStep < DemoSteps.size())
        {
            DemoBudget += RemainingMilliseconds;
            RemainingMilliseconds = 0;
        }

        // The draw pass advances by the frame's last step (session +0x101c). Playing a recording, that is the last step of each recorded frame that ends this frame, so the draw pass keeps the recording machine's pace; none ending, nothing advances.
        const bool bRecordedSteps = DemoStep < DemoSteps.size();
        std::optional<uint32_t> RecordedDrawStep;
        const auto NextStep = [&]() -> std::optional<uint32_t>
        {
            if (DemoStep < DemoSteps.size())
            {
                if (DemoBudget < DemoSteps[DemoStep])
                {
                    return std::nullopt;
                }

                DemoBudget -= DemoSteps[DemoStep];
                if (DemoFrameEnds[DemoStep])
                {
                    RecordedDrawStep = DemoSteps[DemoStep];
                }

                return DemoSteps[DemoStep++];
            }

            return RemainingMilliseconds != 0 ? std::optional(NextGameStep(RemainingMilliseconds, FramePeriod, Demo != nullptr)) : std::nullopt;
        };

        // VoiceQueueUpdate (004132e0) runs at the start of the full EngineUpdateObjects, so a frame of Time Warp's player-only steps leaves the queue alone.
        size_t FrameSteps = 0;
        size_t FrameFullUpdates = 0;
        while (const std::optional<uint32_t> NextStepMilliseconds = NextStep())
        {
            const uint32_t StepMilliseconds = *NextStepMilliseconds;
            // DemoReplayStep (004291d0) takes the next record's input once the game clock reaches its time, staying on the last record; then EngineReplayActionKeys (0043bb00) replays its actions, of which 0x8000 (action-menu) ends the demo.
            uint32_t DemoInput = 0;
            if (Demo && Combat && Player)
            {
                if (Combat->Clock >= (*Demo)[DemoCursor].Time)
                {
                    DemoInput = (*Demo)[DemoCursor].Input;
                    DemoCursor = std::min(DemoCursor + 1, Demo->size() - 1);
                }

                constexpr uint32_t NextWeaponBit = 0x100;
                constexpr uint32_t MapBit = 0x400;
                constexpr uint32_t CyclePanelsBit = 0x4000;
                constexpr uint32_t MenuBit = 0x8000;
                constexpr uint32_t FirstWeaponBit = 0x10000;
                if ((DemoInput & CyclePanelsBit) != 0 && Panel)
                {
                    Panel->CyclePanels(false);
                }

                if ((DemoInput & MapBit) != 0)
                {
                    ToggleMap();
                }

                if ((DemoInput & NextWeaponBit) != 0)
                {
                    SelectPlayerWeapon(*Combat, NextPlayerWeaponSlot(*Combat, Inventory), Inventory, Messages);
                }

                for (size_t Slot = 1; Slot < WeaponKeyCount; ++Slot)
                {
                    if ((DemoInput & (FirstWeaponBit << (Slot - 1))) != 0)
                    {
                        // PlayerSelectWeaponAction (0043bad0) switches only to another slot.
                        if (Combat->PlayerSlot != Slot)
                        {
                            SelectPlayerWeapon(*Combat, Slot, Inventory, Messages);
                        }

                        break;
                    }
                }

                if ((DemoInput & MenuBit) != 0)
                {
                    return FLevelEnd{ .Kind = ELevelEnd::Menu };
                }
            }

            const auto Pressed = [Window](const int Key) { return glfwGetKey(Window, Key) == GLFW_PRESS; };
            if (Player)
            {
                // EngineUpdateObjects clears the lock before its objects update, dead player or not; nothing locks onto a dead player again.
                if (Combat)
                {
                    Combat->bPlayerLocked = false;
                }

                // The dead player's object skips its updates until the timer ends the game (game update result 0).
                if (DeathTimer)
                {
                    *DeathTimer -= int32_t(StepMilliseconds);
                    if (*DeathTimer <= 0)
                    {
                        break;
                    }

                    StepDeathDrift(DeathDrift, *Player, *Level, StepMilliseconds);
                }
                else
                {
                    // The player's update starts with its surprises (FUN_0041d290).
                    if (Combat)
                    {
                        StepSurprises(*Combat, *Level, Bodies, *Player, *PlayerClass, Inventory, Messages, StepMilliseconds);
                    }

                    StepCodeTimeouts(Inventory, *Level, Messages, StepMilliseconds);

                    // ReadPlayerInput through InputActionPressed (0041d4c0): Reversed-commands swaps left with right and the two strafes; Blocked-motor ignores every command.
                    // A held strafe drops the turn on its side; the keyboard's default strafes are Left Shift with an arrow.
                    // The mouse turns toward the sight (InputReadDirection at 0041d7e0); with the absolute command the keyboard's movement keys give a direction, and the player turns toward it and thrusts once facing it.
                    const FSurpriseState& Surprises = Inventory.Surprises;
                    bool bSideLeft = ActionDown(EAction::StrafeLeft);
                    bool bSideRight = ActionDown(EAction::StrafeRight);
                    bool bTurnLeft = false;
                    bool bTurnRight = false;
                    bool bForwardKey = ActionDown(EAction::Forward);
                    bool bBackwardKey = ActionDown(EAction::Backward);
                    // Moving the mouse hands the steering to the sight and a turn key hands it back; a demo steers by its records.
                    const std::pair<int32_t, int32_t> Mouse = ScreenCursor(Window);
                    // With the absolute direction the keys alone steer, so the mouse neither turns the ship nor shows the sight.
                    if (LastMouse && Mouse != *LastMouse && !Demo)
                    {
                        NoteMouseUsed();
                        bMouseSteers = !Settings.bAbsolute;
                        MouseMovedAt = ClockMilliseconds();
                    }

                    LastMouse = Mouse;
                    if ((ActionDown(EAction::Left) && !bSideLeft) || (ActionDown(EAction::Right) && !bSideRight) || Settings.bAbsolute || Demo)
                    {
                        bMouseSteers = false;
                    }

                    if (!bMouseSteers && Settings.bAbsolute)
                    {
                        const FCollisionPoint Keys{
                            .X = float(ActionDown(EAction::Right)) - float(ActionDown(EAction::Left)),
                            .Y = float(bBackwardKey) - float(bForwardKey),
                        };

                        const uint32_t Input = AbsoluteKeyInput(*Player, Keys);
                        bTurnLeft = (Input & PlayerInputTurnLeft) != 0 && !bSideLeft;
                        bTurnRight = (Input & PlayerInputTurnRight) != 0 && !bSideRight;
                        bForwardKey = (Input & PlayerInputForward) != 0;
                        bBackwardKey = (Input & PlayerInputBackward) != 0;
                    }
                    else if (!bMouseSteers)
                    {
                        bTurnLeft = ActionDown(EAction::Left) && !bSideLeft;
                        bTurnRight = ActionDown(EAction::Right) && !bSideRight;
                    }
                    else
                    {
                        SightPosition = Mouse;

                        const FCollisionPoint ToSight{
                            .X = float(Mouse.first - (TruncateLow(Player->Position.X) - int32_t(std::floor(CameraX)))),
                            .Y = float(Mouse.second - (TruncateLow(Player->Position.Y) - int32_t(std::floor(CameraY)))),
                        };

                        const EPlayerTurn Turn = TurnTowardSight(*Player, ToSight);
                        bTurnLeft = Turn == EPlayerTurn::Left && !bSideLeft;
                        bTurnRight = Turn == EPlayerTurn::Right && !bSideRight;
                    }

                    // The pad, a deliberate addition to the original's controls, steers as a twin-stick shooter: the left stick moves by screen direction and the right stick aims.
                    // Without the aim the left stick heads the ship that way as the absolute direction does; with it the ship turns to the aim and the left stick splits into thrust and strafe along the ship.
                    // Firing changes nothing in the steering. A movement key or the mouse hands the steering back.
                    const bool bKeysSteer = ActionDown(EAction::Forward) || ActionDown(EAction::Backward) || ActionDown(EAction::Left) || ActionDown(EAction::Right) || bSideLeft || bSideRight;
                    if (TakeGamepadActivity() && !Demo)
                    {
                        bPadSteers = true;
                        bMouseSteers = false;
                    }
                    else if (bKeysSteer)
                    {
                        bPadSteers = false;
                    }

                    bPadSteers = bPadSteers && !bMouseSteers && !Demo;
                    float PadTurnRate = 1.f;
                    if (bPadSteers)
                    {
                        const std::optional<std::pair<float, float>> Stick = GamepadMoveStick();
                        const FCollisionPoint Way = Stick ? FCollisionPoint{ .X = Stick->first, .Y = Stick->second } : FCollisionPoint{};
                        // The stick's turn eases in: slow for a slight push or near the stick's way, the class's own rate at full push and three directions off.
                        const auto EasedTurnRate = [&](const FCollisionPoint Toward, const float Push)
                        {
                            constexpr float SlowestTurnRate = 0.2f;
                            constexpr float EaseDirections = 3.f;
                            const float Ease = std::clamp(AimOffDirections(*Player, Toward) / EaseDirections, 0.f, 1.f);
                            return std::max(SlowestTurnRate, Push * Ease);
                        };

                        // The aim assist bends Axis onto the hunter in view and in clear sight closest to it within the assist cone, and holds it while Axis stays within the wider hold cone.
                        const auto Assisted = [&](const FCollisionPoint Axis) -> std::optional<FCollisionPoint>
                        {
                            constexpr float SightRadius = 1.f;
                            const float AxisLength = std::hypot(Axis.X, Axis.Y);
                            const auto Along = [&](const FObjectBody& Body)
                            {
                                const float DX = Body.State.Position.X - Player->Position.X;
                                const float DY = Body.State.Position.Y - Player->Position.Y;
                                const float Length = std::hypot(DX, DY);
                                return Length > 0.f && AxisLength > 0.f ? (DX * Axis.X + DY * Axis.Y) / (Length * AxisLength) : -1.f;
                            };

                            const auto CanAssist = [&](const FObjectBody& Body)
                            {
                                const float X = Body.State.Position.X - float(std::floor(CameraX));
                                const float Y = Body.State.Position.Y - float(std::floor(CameraY));
                                return X >= 0.f && Y >= 0.f && X < float(ScreenWidth) && Y < float(ScreenHeight) && IsAutoAimTarget(Body, *Level) &&
                                       !QueryTerrainCollision(*Terrain, { .Center = Player->Center, .Radius = SightRadius }, { .Center = Body.State.Center, .Radius = SightRadius }, true);
                            };

                            const auto Held = AssistTarget ? std::ranges::find(Bodies, *AssistTarget, &FObjectBody::ObjectIndex) : Bodies.end();
                            if (Held == Bodies.end() || Along(*Held) <= AssistKeepCos || !CanAssist(*Held))
                            {
                                AssistTarget.reset();
                                float Best = AssistCos;
                                for (const FObjectBody& Body : Bodies)
                                {
                                    if (const float Score = Along(Body); Score > Best && CanAssist(Body))
                                    {
                                        Best = Score;
                                        AssistTarget = Body.ObjectIndex;
                                    }
                                }
                            }

                            const auto Found = AssistTarget ? std::ranges::find(Bodies, *AssistTarget, &FObjectBody::ObjectIndex) : Bodies.end();
                            if (Found == Bodies.end())
                            {
                                return std::nullopt;
                            }

                            return FCollisionPoint{ .X = Found->State.Position.X - Player->Position.X, .Y = Found->State.Position.Y - Player->Position.Y };
                        };

                        if (const std::optional<std::pair<float, float>> AimStick = GamepadAimStick())
                        {
                            // By hand the facing holds until the aim is three quarters of a direction off it, so a stick resting between two directions does not twitch;
                            // on a hunter it turns at the class's own rate onto the direction nearest it.
                            constexpr float StickHoldDirections = 0.75f;
                            const std::optional<FCollisionPoint> Target = Assisted({ .X = AimStick->first, .Y = AimStick->second });
                            const FCollisionPoint Aim = Target.value_or(FCollisionPoint{ .X = AimStick->first, .Y = AimStick->second });
                            PadTurnRate = EasedTurnRate(Aim, Target ? 1.f : GamepadAimPush());
                            const uint32_t Input = Stick ? FacingMoveInput(*Player, Way) : 0;
                            const EPlayerTurn Turn = TurnTowardAim(*Player, Aim, Target ? 0.f : StickHoldDirections);
                            bForwardKey = (Input & PlayerInputForward) != 0;
                            bBackwardKey = (Input & PlayerInputBackward) != 0;
                            bSideLeft = (Input & PlayerInputStrafeLeft) != 0;
                            bSideRight = (Input & PlayerInputStrafeRight) != 0;
                            // The aim keeps turning while the ship strafes.
                            bTurnLeft = Turn == EPlayerTurn::Left;
                            bTurnRight = Turn == EPlayerTurn::Right;
                        }
                        else
                        {
                            // Single-stick: while the pad fires, the assist bends the heading (the stick's way, or the facing with the stick at rest), so the ship steers onto a hunter without strafing.
                            const std::optional<FCollisionPoint> Target = IsGamepadActionDown(EAction::Fire) ? Assisted(Stick ? Way : PlayerFacing(*Player)) : std::nullopt;
                            if (!Target)
                            {
                                AssistTarget.reset();
                            }

                            const FCollisionPoint Heading = Target.value_or(Way);
                            // Squared, so the left stick turns gently until pushed well out; it also sets the speed, which stays linear.
                            PadTurnRate = Target ? EasedTurnRate(Heading, 1.f) : Stick ? EasedTurnRate(Heading, GamepadThrottle() * GamepadThrottle()) : 1.f;
                            const uint32_t Input = Stick ? StickMoveInput(*Player, Heading) : 0;
                            const EPlayerTurn TargetTurn = Target ? TurnTowardAim(*Player, *Target) : EPlayerTurn::None;
                            bForwardKey = (Input & PlayerInputForward) != 0;
                            bBackwardKey = (Input & PlayerInputBackward) != 0;
                            bSideLeft = false;
                            bSideRight = false;
                            // On a target the turn is exact, not within the stick's one direction of slack.
                            bTurnLeft = Target ? TargetTurn == EPlayerTurn::Left : (Input & PlayerInputTurnLeft) != 0;
                            bTurnRight = Target ? TargetTurn == EPlayerTurn::Right : (Input & PlayerInputTurnRight) != 0;
                        }
                    }

                    // Extasy (object flag 0x1000000) holds the thrust full forward whatever the keys say.
                    const bool bForward = Surprises.Active == ESurprise::Extasy || bForwardKey;
                    bThrustInput = bForward && !bFinaleStarted;
                    const bool bLeft = Surprises.bReversed ? bTurnRight : bTurnLeft;
                    const bool bRight = Surprises.bReversed ? bTurnLeft : bTurnRight;
                    const bool bStrafeLeft = Surprises.bReversed ? bSideRight : bSideLeft;
                    const bool bStrafeRight = Surprises.bReversed ? bSideLeft : bSideRight;
                    // Unlike the original, the finale takes the controls away, so nothing can undo the win.
                    FPlayerCommand Command = Surprises.bBlockedMotor || bFinaleStarted ? FPlayerCommand{}
                                                                      : PlayerCommandFromKeys(bForward, bBackwardKey && Surprises.Active != ESurprise::Extasy, bLeft, bRight,
                                                                          bStrafeLeft, bStrafeRight);
                    // ReplayPlayerInput (00438800) puts the player where the record before the cursor has it, facing its way, with the move as its velocity in collision units, and drives with the replayed input.
                    if (Demo && DemoCursor >= 1)
                    {
                        const FDemoRecord& Placed = (*Demo)[DemoCursor - 1];
                        if (Player->Position.X != Placed.X || Player->Position.Y != Placed.Y)
                        {
                            Player->Position = { .X = Placed.X, .Y = Placed.Y };
                            Player->Center = CollisionFromWorld(Player->Position);
                            const FCollisionPoint Before = CollisionFromWorld(Player->PreviousPosition);
                            Player->Velocity = { .X = Player->Center.X - Before.X, .Y = Player->Center.Y - Before.Y };
                        }

                        if (Placed.Direction >= 0 && Placed.Direction < ObjectDirectionCount)
                        {
                            Player->Direction = Placed.Direction;
                            Player->Pose = Player->TargetPose = Placed.Direction * (PlayerPoseCount / ObjectDirectionCount) + 1;
                        }

                        Command = PlayerCommandFromInput(DemoInput);
                        bThrustInput = (DemoInput & PlayerInputForward) != 0;
                    }

                    FMovementClass Movement = *PlayerClass;
                    Movement.TurnTimeout = int(float(Movement.TurnTimeout) / PadTurnRate);
                    // The left stick's push sets the top speed and the strafe: thrust only pushes below a tenth of Speed-max, as the low speed relies on.
                    if (bPadSteers && GamepadMoveStick())
                    {
                        const float Throttle = GamepadThrottle();
                        Movement.SpeedMax *= Throttle;
                        Command.Strafe *= Throttle;
                    }

                    if (const FObjectBody* const Struck = StepPlayer(*Player, Movement, Command, StepMilliseconds, *Terrain, *Level, Bodies))
                    {
                        ReportDoorContact(*Doors, *Struck, *Player, Inventory, Messages);
                    }

                    if (Combat)
                    {
                        ThrowPlayerBounceSpark(*Combat, *Player, Inventory.Surprises.Active);
                    }

                    // EngineUpdateObjects puts the sound listener where the player stands (SoundSetListener at 0045edb0).
                    SetSoundListener(Player->Position.X, Player->Position.Y, PlayerObject->Altitude);
                    if (Combat)
                    {
                        SetVoiceClock(Combat->Clock);
                        StepPlayerVoices(Combat->Clock, bFireInput);
                    }
                }

                // EngineRunLevel runs the full EngineUpdateObjects only when Time Warp's counter (session +0x21f0) has run out, then sets it to the divisor (+0x21f4);
                // the steps between update the player alone, so the rest of the level moves at a quarter of its speed.
                FSurpriseState& Warp = Inventory.Surprises;
                const bool bFullUpdate = Warp.WarpCounter-- == 0;
                ++FrameSteps;
                FrameFullUpdates += bFullUpdate ? 1 : 0;
                if (bFullUpdate)
                {
                    Warp.WarpCounter = Warp.WarpDivisor;
                    const FPlayerTarget Pushed{ .State = *Player, .Radius = PlayerClass->Radius, .Inventory = Inventory, .ObjectIndex = PlayerIndex };
                    const FCollisionPoint Push = StepObjectBodies(Bodies, StepMilliseconds, *Terrain, *Level, &Pushed);
                    Player->Velocity.X = float(double(Push.X) + double(Player->Velocity.X));
                    Player->Velocity.Y = float(double(Push.Y) + double(Player->Velocity.Y));
                    Player->bPushed = Player->bPushed || Push.X != 0.f || Push.Y != 0.f;
                }

                if (!DeathTimer)
                {
                    StepShields(bFullUpdate ? std::span<FObjectBody>(Bodies) : std::span<FObjectBody>(), *Level, Inventory);
                }

                const FPlayerTarget Rider{ .State = *Player, .Radius = PlayerClass->Radius, .Inventory = Inventory, .ObjectIndex = PlayerIndex };
                if (bFullUpdate && !bFinaleStarted)
                {
                    StepActors(Combat ? &*Combat : nullptr, Bodies, StepMilliseconds, *Terrain, *Level, &Rider);
                }

                if (const FDoor* const Lift = bFullUpdate ? StepDoors(*Doors, *Level, Bodies, Rider, StepMilliseconds, Messages) : nullptr; Lift && !NextLevel && !DeathTimer)
                {
                    // A starred 3do-file (only "*End of Tower 3*" in the campaign) ends the game instead of loading a level.
                    NextLevel = Lift->NextLevel.starts_with('*') ? Lift->NextLevel : NextLevelPath(LevelPath, *Lift);
                    // ObjectUpdateLevelExit drops the queued lines and says Well Done.
                    constexpr uint32_t WellDoneHold = 10000;
                    ClearVoices();
                    if (QueueVoice(EVoice::WellDone, 0, VoiceDuration, WellDoneHold) && GameAudio)
                    {
                        GameAudio->UpdateVoices();
                    }
                }

                if (Combat)
                {
                    const float MoneyBefore = Inventory.Money;
                    Combat->Clock += StepMilliseconds;
                    const float EnergyBefore = Inventory.Energy;
                    const float ShieldBefore = Inventory.Shield;
                    if (bFullUpdate && !bFinaleStarted)
                    {
                        StepGenerators(*Combat, *Level, Bodies, Rider, StepMilliseconds);
                    }

                    constexpr uint32_t FireBit = 0x2;
                    const bool bLiveFire = Demo ? (DemoInput & FireBit) != 0 : ActionDown(EAction::Fire);
                    bFireInput = bLiveFire;
                    const bool bFire = !Inventory.Surprises.bBlockedMotor && !bFinaleStarted && bLiveFire;
                    if (!DeathTimer)
                    {
                        StepPlayerWeapon(*Combat, bFire, *Player, *PlayerObject, PlayerIndex, PlayerSpriteSize, Inventory, Messages);
                    }

                    if (bFullUpdate)
                    {
                        if (!bFinaleStarted)
                        {
                            StepTurrets(*Combat, StepMilliseconds, *Terrain, *Level, Bodies, *Player);
                        }

                        StepProjectiles(*Combat, StepMilliseconds, *Terrain, *Level, Bodies,
                            { .State = *Player, .Radius = PlayerClass->Radius, .Inventory = Inventory, .ObjectIndex = PlayerIndex }, Messages);
                    }

                    Player->Velocity = { .X = Player->Velocity.X + Inventory.Shove.X, .Y = Player->Velocity.Y + Inventory.Shove.Y };
                    Inventory.Shove = {};
                    // EngineRunLevel each step: once the fast-kill window closes with the player alive, two or more kills in it pay ((kills - 2) * 5 + 10) * 1000, say so for 8 seconds in red v-bonus font 5, fading, and cheer by the game clock.
                    if (Combat->FastKillTimer > int32_t(StepMilliseconds))
                    {
                        Combat->FastKillTimer -= int32_t(StepMilliseconds);
                    }
                    else if (Inventory.Energy > 0.f)
                    {
                        Combat->FastKillTimer = 0;
                        if (Combat->FastKillCount > 1)
                        {
                            constexpr int32_t BonusX = 100;
                            constexpr int32_t BonusRise = 0x66;
                            constexpr uint32_t BonusLifeMilliseconds = 8000;
                            constexpr uint32_t BonusFont = 5;
                            constexpr uint32_t BonusColor = 0xff2010;
                            constexpr int32_t BonusBlinkMilliseconds = 10;
                            const int32_t Bonus = ((Combat->FastKillCount - 2) * 5 + 10) * 1000;
                            Inventory.Money += float(Bonus);
                            Inventory.Earned += float(Bonus);
                            Messages.Add({
                                .Text = Format("Well done %s !!!\nFast Kill Bonus +%d $", Settings.PlayerName, Bonus),
                                .X = float(BonusX),
                                .Y = float(int32_t(ScreenHeight) / 2 - BonusRise),
                                .LifeMilliseconds = BonusLifeMilliseconds,
                                .bTypewriter = true,
                                .Gaf = EMessageGaf::Bonus,
                                .Font = BonusFont,
                                .Color = { .Diffuse = BonusColor },
                                .BlinkPeriod = BonusBlinkMilliseconds,
                                .bFade = true,
                            }, EMessagePlacement::Always);
                            constexpr std::array FastKillVoices = { EVoice::WellDone, EVoice::Yeepee, EVoice::ComeOn, EVoice::Ariba, EVoice::Laugh, EVoice::TheBest, EVoice::WantMore,
                                EVoice::Hey };
                            constexpr uint32_t CheerDelay = 500;
                            constexpr uint32_t CheerDuration = 1000;
                            constexpr uint32_t CheerHold = 5000;
                            QueueVoice(FastKillVoices[Combat->Clock % FastKillVoices.size()], CheerDelay, CheerDuration, CheerHold);
                        }

                        Combat->FastKillCount = 0;
                    }

                    // FUN_0043db70 starts the finale: the motor channel stops and Yeepee replaces the queued lines. With Gamma FX each flash plays electric.wav.
                    if (Combat->bFinale && !bFinaleStarted)
                    {
                        bFinaleStarted = true;
                        FinaleTimer = FinaleMilliseconds;
                        FinaleFlashTimer = FinaleFlashMilliseconds;
                        bFinaleFlash = true;
                        constexpr uint32_t YeepeeHold = 10000;
                        ClearVoices();
                        if (QueueVoice(EVoice::Yeepee, 0, VoiceDuration, YeepeeHold) && GameAudio)
                        {
                            GameAudio->UpdateVoices();
                        }

                        if (GameAudio)
                        {
                            GameAudio->StopMotor();
                            if (Settings.Details.bGammaFx)
                            {
                                GameAudio->PlayFinaleFlash();
                            }
                        }
                    }
                    else if (FinaleTimer > 0 && Settings.Details.bGammaFx && FinaleTimer >= FinaleFadeMilliseconds)
                    {
                        FinaleFlashTimer -= int32_t(StepMilliseconds);
                        if (FinaleFlashTimer < 1)
                        {
                            FinaleFlashTimer = FinaleFlashMilliseconds;
                            bFinaleFlash = true;
                            if (GameAudio)
                            {
                                GameAudio->PlayFinaleFlash();
                            }
                        }
                    }

                    if (FinaleTimer > 0)
                    {
                        FinaleTimer -= int32_t(StepMilliseconds);
                        if (FinaleTimer <= 0 && !NextLevel)
                        {
                            bShowNetworkFailure = true;
                            NextLevel = "*";
                        }
                    }

                    if (Inventory.Money != MoneyBefore || Inventory.Energy != EnergyBefore || Inventory.Shield != ShieldBefore)
                    {
                        std::printf("Energy %.0f, shield %.0f, money %.0f\n", Inventory.Energy, Inventory.Shield, Inventory.Money);
                        std::fflush(stdout);
                    }

                    // Shots and blasts still in flight during the finale leave the player unharmed.
                    if (bFinaleStarted)
                    {
                        Inventory.Energy = std::max(Inventory.Energy, EnergyBefore);
                        Inventory.Shield = std::max(Inventory.Shield, ShieldBefore);
                    }

                    if (!Demo)
                    {
                        ApplyCheats(Cheats, Inventory);
                    }

                    // Spent energy kills the player like any object: its explosions go off and the object stays hidden.
                    if (!DeathTimer && Inventory.Energy <= 0.f)
                    {
                        ExplodePlayer(*Combat, Player->Position, PlayerObject->Altitude);
                        PlayerObject->bRemoved = true;
                        DeathTimer = DeathMilliseconds;
                        Player->bDying = true;
                        if (GameAudio)
                        {
                            GameAudio->PlayDeath();
                            GameAudio->StopMotor();
                        }

                        // With Gamma FX the screen turns red until the game ends.
                        constexpr int32_t DeathRed = 0x50;
                        if (Settings.Details.bGammaFx)
                        {
                            Inventory.Surprises.Gamma = { DeathRed, 0, 0 };
                        }
                    }
                }
                // Objects the step created, such as dropped items, join the pickups and the drawn objects.
                if (Combat)
                {
                    for (const size_t Created : Combat->CreatedObjects)
                    {
                        if (std::optional<FPickup> Pickup = CreatePickup(*Level, Created))
                        {
                            Pickups.push_back(std::move(*Pickup));
                        }

                        if (std::expected<void, std::string> Added = AddObjectSprites(*Objects, Archive, Renderer, *Level, Created); !Added)
                        {
                            std::fprintf(stderr, "%s\n", Added.error().c_str());
                        }
                    }

                    ActorAnimations.resize(Level->Objects.size());
                    for (const size_t Created : Combat->CreatedObjects)
                    {
                        const auto Body = std::ranges::find(Bodies, Created, &FObjectBody::ObjectIndex);
                        ActorAnimations[Created] = Body == Bodies.end() ? std::nullopt : CreateActorAnimation(*Body, *Level, *Objects);
                    }

                    // Dropped items, created mines and births play their looping animation like the placed objects.
                    for (const FObjectSprite& Sprite : Objects->Sprites)
                    {
                        if (std::ranges::contains(Combat->CreatedObjects, Sprite.ObjectIndex))
                        {
                            if (std::optional<FPlacedAnimation> Placed = PlacedAnimationFor(Sprite, *Objects, *Level, ActorAnimations))
                            {
                                PlacedAnimations.push_back(std::move(*Placed));
                            }
                        }
                    }

                    Combat->CreatedObjects.clear();
                }

                if (!DeathTimer && CollectPickups(*Player, *PlayerClass, Inventory, Pickups, *Level, Messages, Combat ? &*Combat : nullptr) != 0)
                {
                    if (GameAudio)
                    {
                        GameAudio->PlayPickup();
                    }

                    std::printf("Energy %.0f, shield %.0f, money %.0f\n", Inventory.Energy, Inventory.Shield, Inventory.Money);
                    std::fflush(stdout);
                }

                const float CashBeforePlot = Inventory.Money;
                if (StepSavingPlots(Saving, SavingPlots, *Level, *Player, PlayerClass->Radius, Inventory, Messages, ClockMilliseconds(), Settings.PlayerName))
                {
                    if (GameAudio && Inventory.Money != CashBeforePlot)
                    {
                        GameAudio->PlayMoney();
                    }

                    SyncObjects();
                    PendingSave = CurrentSession();
                    Renderer.RequestCapture(ThumbnailWidth, ThumbnailHeight);
                }

                // The update pass of MessagesUpdate (004315f0) follows the game update.
                Messages.Update(int32_t(StepMilliseconds), 0, 0, nullptr);

                // The update pass after each step uses the view the previous frame scrolled to.
                const FViewCells View = ViewCellsAround(int(std::floor(CameraX)), int(std::floor(CameraY)), *Level);
                if (Combat)
                {
                    StepObjectBobs(*Combat, *Level, Bodies, StepMilliseconds, View);
                }

                AnimateActors(ActorAnimations, Bodies, *Level, *Objects, View, int32_t(StepMilliseconds));
                SyncGeneratorLights(PlacedAnimations, *Objects, Bodies);
                StepPlacedAnimations(PlacedAnimations, *Objects, *Level, View, int32_t(StepMilliseconds), false);
                if (Combat && !Settings.Details.bLowDetails)
                {
                    StepDecorAnimations(Combat->DecorAnimations, *Objects, View, Combat->Clock, int32_t(StepMilliseconds));
                }

                // The panel's update pass follows the objects' (PanelUpdate at 00435000 with its draw flag clear).
                if (Panel)
                {
                    Panel->Step(PanelValues(), int32_t(StepMilliseconds), Combat ? Combat->MiscRandom : NoMiscRandom);
                    PayForMap();
                }

                LastStepMilliseconds = StepMilliseconds;
            }
            else
            {
                const double ScrollStep = StepMilliseconds * ScrollSpeed / MillisecondsPerSecond;
                CameraX += (Pressed(GLFW_KEY_RIGHT) - Pressed(GLFW_KEY_LEFT)) * ScrollStep;
                CameraY += (Pressed(GLFW_KEY_DOWN) - Pressed(GLFW_KEY_UP)) * ScrollStep;
            }
        }

        // Game over (EngineGameOver at 00445a40): the game-over image, then the menu.
        if (DeathTimer && *DeathTimer <= 0)
        {
            // EngineGameOver drops the queued lines and says Game Over.
            ClearVoices();
            if (QueueVoice(EVoice::GameOver, 0, VoiceDuration, 0) && GameAudio)
            {
                GameAudio->UpdateVoices();
            }

            // EngineGameOver sets the user's gamma back, so the death's red does not tint the game-over image or the score table.
            Renderer.ResetGamma();
            ShowImage(Window, Renderer, Archive, "common\\data\\extra\\game-over.gaf");
            ShowFinalScore();
            return FLevelEnd{ .Kind = ELevelEnd::Menu };
        }

        if (Player)
        {
            SyncObjects();
            // The original's view follows the player's rounded position (SpriteCoordinate); the port keeps the exact one, whose whole part is that view and whose fraction shifts the drawn level, so the picture does not step a pixel at a time as the ship slows.
            const int ViewWidth = int(ScreenWidth);
            const int ViewHeight = int(ScreenHeight);
            constexpr double RoundingHalf = 0.5;
            const double TargetX = std::clamp(double(Player->Position.X) + RoundingHalf - double(ViewWidth / 2), 0., double(std::max(0, int(Level->WorldExtentX) - ViewWidth)));
            const double TargetY = std::clamp(double(Player->Position.Y) + RoundingHalf - double(ViewHeight / 2), 0., double(std::max(0, int(Level->WorldExtentY) - ViewHeight)));
            // The death drift turns square corners at full speed; the original's view snaps after it, the port's eases after it so the turns do not jar.
            const uint32_t Now = ClockMilliseconds();
            if (DeathTimer && DeathCameraAt)
            {
                constexpr double DeathCameraLagMilliseconds = 400.;
                const double Ease = 1. - std::exp(-double(Now - *DeathCameraAt) / DeathCameraLagMilliseconds);
                CameraX += (TargetX - CameraX) * Ease;
                CameraY += (TargetY - CameraY) * Ease;
            }
            else
            {
                CameraX = TargetX;
                CameraY = TargetY;
            }

            DeathCameraAt = DeathTimer ? std::optional(Now) : std::nullopt;
        }

        CameraX = std::clamp(CameraX, 0.0, std::max(0.0, double(MapWidth - ScreenWidth)));
        CameraY = std::clamp(CameraY, 0.0, std::max(0.0, double(MapHeight - ScreenHeight)));
        // EngineRunLevel moves the screen shake of a trap, Destroy-around or a blast on the player (session +0x2200 and +0x2204) one step toward still and flips its side every frame, and adds it to the view after the clamp.
        const auto StepShake = [](int& Offset)
        {
            if (Offset != 0)
            {
                Offset = -(Offset < 0 ? Offset + 1 : Offset - 1);
            }

            return double(Offset);
        };

        CameraX -= StepShake(Inventory.Surprises.ShakeX);
        CameraY -= StepShake(Inventory.Surprises.ShakeY);
        const uint32_t DrawStepMilliseconds = bRecordedSteps ? RecordedDrawStep.value_or(0) : LastStepMilliseconds;
        AnimateActors(ActorAnimations, Bodies, *Level, *Objects, ViewCellsAround(int(std::floor(CameraX)), int(std::floor(CameraY)), *Level),
            int32_t(DrawStepMilliseconds));
        SyncGeneratorLights(PlacedAnimations, *Objects, Bodies);
        StepPlacedAnimations(PlacedAnimations, *Objects, *Level, ViewCellsAround(int(std::floor(CameraX)), int(std::floor(CameraY)), *Level), int32_t(DrawStepMilliseconds), true);
        UpdateObjectSprites(*Objects, *Level, ActorAnimations, *Doors, PlacedAnimations);
        if (Player)
        {
            // The player's 48 poses are the frames of the rot animation that follows its 24 direction animations; odd poses match them.
            const size_t RotAnimation = size_t(PlayerObject->GafIndex - 1 + ObjectDirectionCount);
            for (FObjectSprite& Sprite : Objects->Sprites)
            {
                const std::vector<Gaf::FAnimation>& Animations = Objects->Animations[Sprite.SheetIndex];
                if (Sprite.ObjectIndex == PlayerIndex && !Sprite.bShadow && RotAnimation < Animations.size() &&
                    Animations[RotAnimation].Frames.size() == size_t(PlayerPoseCount))
                {
                    Sprite.Frame = Animations[RotAnimation].Frames[size_t(Player->Pose - 1)];
                    const std::vector<FSpriteFrame>& Frames = Objects->Sheets[Sprite.SheetIndex].Frames;
                    if (Sprite.Frame.BitmapIndex != 0 && Sprite.Frame.BitmapIndex <= Frames.size())
                    {
                        const FSpriteFrame& Bitmap = Frames[Sprite.Frame.BitmapIndex - 1];
                        PlayerSpriteSize = float(std::min(Bitmap.Width, Bitmap.Height));
                    }
                }
            }
        }

        // ShieldAlarmUpdate (0043e370), each frame: with the panel in mode 0 or 1 and the shield at 1% or less, shield-alarm.wav sounds once a second and, with HUD Green Info, "DANGER : SHIELD IS LOW" stays up at 100, 100; the other modes show the bars' own warning.
        if (Player && Panel && !DeathTimer && Panel->GetMode() <= 1)
        {
            constexpr float AlarmRatio = 0.01f;
            constexpr int32_t AlarmPeriodMilliseconds = 1000;
            constexpr int32_t ShieldNoteX = 100;
            constexpr int32_t ShieldNoteY = 100;
            constexpr uint32_t ShieldNoteLifeMilliseconds = 2000;
            constexpr uint32_t PanelScreenFont = 3;
            ShieldAlarmTimer -= int32_t(DrawStepMilliseconds);
            if (ShieldAlarmTimer < 1 && Inventory.ShieldMax != 0.f && Inventory.Shield / Inventory.ShieldMax <= AlarmRatio)
            {
                ShieldAlarmTimer = AlarmPeriodMilliseconds;
                if (GameAudio)
                {
                    GameAudio->PlayShieldAlarm();
                }

                if (Settings.Details.bGreenInfo && Messages.Exists(ShieldNoteX, ShieldNoteY))
                {
                    Messages.SetLife(ShieldNoteX, ShieldNoteY, ShieldNoteLifeMilliseconds);
                }
                else if (Settings.Details.bGreenInfo)
                {
                    Messages.Add({
                        .Text = std::string(Localize("DANGER : SHIELD IS LOW")),
                        .X = float(ShieldNoteX),
                        .Y = float(ShieldNoteY),
                        .LifeMilliseconds = ShieldNoteLifeMilliseconds,
                        .bTypewriter = true,
                        .Gaf = EMessageGaf::Panel,
                        .Font = PanelScreenFont,
                    }, EMessagePlacement::Replace);
                }
            }
        }

        // EngineRunLevel runs the motor (PlayerUpdateMotorSound (00445c50)) while the player lives and no lift is taking it away.
        // The darkness and the extasy surprises play their own tunes (SurpriseStart at 0041c390) and give the previous one back when they end (SurpriseEnd).
        if (GameAudio && Player && PlayerClass)
        {
            if (Inventory.Energy > 0.f && !NextLevel)
            {
                GameAudio->UpdateMotor(*Player, PlayerClass->ThrustMax, Inventory.Surprises.bBlockedMotor, bThrustInput);
            }

            // ObjectsUpdateWeaponSounds (0043df70): object flag 2 is the trigger, which a jammed weapon, a blocked motor and invisibility clear.
            if (Combat && Combat->PlayerSlot >= 1 && Combat->PlayerSlot <= Combat->PlayerWeapons.size())
            {
                if (HeardWeaponSwitches && *HeardWeaponSwitches != Combat->WeaponSwitches)
                {
                    // PlayerSelectWeapon also names the slot: Gun for slot 1 through Mine for slot 9.
                    GameAudio->PlayWeaponSwitch();
                    constexpr size_t NamedSlots = 9;
                    constexpr uint32_t SlotVoiceDelay = 750;
                    constexpr uint32_t SlotVoiceDuration = 500;
                    if (Combat->PlayerSlot >= 1 && Combat->PlayerSlot <= NamedSlots)
                    {
                        QueueVoice(EVoice(size_t(EVoice::Gun) + Combat->PlayerSlot - 1), SlotVoiceDelay, SlotVoiceDuration, 0);
                    }
                }

                HeardWeaponSwitches = Combat->WeaponSwitches;
                const FWeaponClass& Weapon = Combat->Weapons[Combat->PlayerWeapon.Weapon];
                const FAmmoStock* const Stock = PlayerSlotAmmo(*Combat, Inventory);
                const bool bFiring = bFireInput && !DeathTimer && Inventory.Surprises.JammedWeapon != Combat->PlayerWeapon.Weapon &&
                    !Inventory.Surprises.bBlockedMotor && !Player->bInvisible;
                GameAudio->UpdatePlayerWeapon(Weapon, bFiring, Stock != nullptr, Stock ? Stock->Count : 0.f);
            }

            // Every other armed object of the level, its trigger being the shots its weapon took since the last frame.
            if (Combat)
            {
                for (FObjectBody& Body : Bodies)
                {
                    FWeaponState* State = nullptr;
                    const FAmmoStock* Stock = nullptr;
                    if (Body.Turret)
                    {
                        State = &Body.Turret->Weapon;
                        Stock = &Body.Turret->Ammo;
                    }
                    else if (Body.Actor && Body.Actor->Seeker && Body.Actor->Seeker->Weapon)
                    {
                        State = &Body.Actor->Seeker->WeaponState;
                        Stock = &Body.Actor->Seeker->Ammo;
                    }

                    if (!State || Level->Objects[Body.ObjectIndex].bRemoved || State->Weapon >= Combat->Weapons.size())
                    {
                        continue;
                    }

                    const FWeaponClass& Weapon = Combat->Weapons[State->Weapon];
                    GameAudio->UpdateWeapon(Weapon, State->bSoundStarting, State->bSoundFiring, State->bSoundTrigger && !Body.State.bInvisible, true, Stock->Count, 0,
                        Weapon.SoundChannelMask, Weapon.SoundPriority, false);
                    State->bSoundTrigger = false;
                }
            }

            const ESurprise Surprise = Inventory.Surprises.Active;
            const bool bTune = Surprise == ESurprise::Darken || Surprise == ESurprise::Extasy;
            if (Surprise != TuneSurprise)
            {
                if (TuneSurprise != ESurprise::None)
                {
                    GameAudio->RestoreMusic();
                }

                constexpr int DarkenTrack = 2;
                constexpr int ExtasyTrack = 3;
                if (bTune)
                {
                    GameAudio->SwitchMusic(Surprise == ESurprise::Darken ? DarkenTrack : ExtasyTrack);
                }

                TuneSurprise = bTune ? Surprise : ESurprise::None;
            }
        }

        if (!Renderer.BeginFrame())
        {
            glfwWaitEventsTimeout(0.1);
            continue;
        }

        const int OriginX = int(std::floor(CameraX));
        const int OriginY = int(std::floor(CameraY));
        Renderer.SetViewShift(float(OriginX - CameraX), float(OriginY - CameraY));
        const uint32_t ClampedOriginX = uint32_t(std::max(0, OriginX));
        const uint32_t ClampedOriginY = uint32_t(std::max(0, OriginY));
        const uint32_t FirstX = ClampedOriginX / BlockWidth;
        const uint32_t FirstY = ClampedOriginY / BlockHeight;
        const uint32_t EndX = std::min(Level->GridWidth, (ClampedOriginX + uint32_t(ScreenWidth) - 1) / BlockWidth + 1);
        const uint32_t EndY = std::min(Level->GridHeight, (ClampedOriginY + uint32_t(ScreenHeight) - 1) / BlockHeight + 1);
        // Runtime FX join the placed objects in the original depth order.
        std::vector<FObjectSprite> Sprites = Objects->Sprites;
        if (Combat)
        {
            for (const FEffect& Effect : Combat->Effects)
            {
                const FEffectClass& Class = Combat->EffectClasses[Effect.ClassIndex];
                const auto Sheet = Objects->SheetIndices.find(Class.GafPath);
                if (Effect.Frame == 0 || Sheet == Objects->SheetIndices.end())
                {
                    continue;
                }

                const Gaf::FAnimationFrame& Frame = Objects->Animations[Sheet->second][size_t(Class.GafIndex - 1)].Frames[Effect.Frame - 1];
                const int64_t GroundY = SpriteCoordinate(Effect.Position.Y);
                Sprites.push_back({
                    .SheetIndex = Sheet->second,
                    .ObjectIndex = NoObjectIndex,
                    .Frame = Frame,
                    .X = float(SpriteCoordinate(Effect.Position.X)),
                    .Y = float(GroundY) - Effect.Altitude,
                    .Depth = SpriteDepth(GroundY, false, false, false),
                    .Blend = FrameBlend(Frame),
                    .Stretch = Class.Stretch,
                });
            }

            // The orbiting FX, drawn like any FX object unless hidden (object flag 8).
            for (const FOrbiter& Orbiter : Combat->Orbiters)
            {
                const FEffect& Effect = Orbiter.Effect;
                const FEffectClass& Class = Combat->EffectClasses[Effect.ClassIndex];
                const auto Sheet = Objects->SheetIndices.find(Class.GafPath);
                if (Orbiter.bHidden || Effect.Frame == 0 || Sheet == Objects->SheetIndices.end())
                {
                    continue;
                }

                const Gaf::FAnimationFrame& Frame = Objects->Animations[Sheet->second][size_t(Class.GafIndex - 1)].Frames[Effect.Frame - 1];
                const int64_t GroundY = SpriteCoordinate(Effect.Position.Y);
                Sprites.push_back({
                    .SheetIndex = Sheet->second,
                    .ObjectIndex = NoObjectIndex,
                    .Frame = Frame,
                    .X = float(SpriteCoordinate(Effect.Position.X)),
                    .Y = float(GroundY) - Effect.Altitude,
                    .Depth = SpriteDepth(GroundY, false, false, false),
                    .Blend = FrameBlend(Frame),
                    .Stretch = Class.Stretch,
                });
            }

            // The trails, things of one pose that play their animation over their life; Is-detail ones go with low details.
            for (const FTrail& Trail : Combat->Trails)
            {
                const auto Template = Level->ClassObjects.find(Trail.ClassName);
                if (Template == Level->ClassObjects.end() || (Template->second.bDetail && Settings.Details.bLowDetails) || Template->second.GafIndex == 0)
                {
                    continue;
                }

                const FLevelObject& Class = Template->second;
                const auto Sheet = Objects->SheetIndices.find(Class.GafPath);
                const size_t Animation = size_t(Class.GafIndex - 1);
                if (Sheet == Objects->SheetIndices.end() || Animation >= Objects->Animations[Sheet->second].size())
                {
                    continue;
                }

                const Gaf::FAnimation& Played = Objects->Animations[Sheet->second][Animation];
                const uint32_t FrameNumber = AnimationFrameAt(Played, Trail.Age);
                if (FrameNumber == 0 || Played.Frames[FrameNumber - 1].BitmapIndex == 0)
                {
                    continue;
                }

                const Gaf::FAnimationFrame& Frame = Played.Frames[FrameNumber - 1];
                const int64_t GroundY = SpriteCoordinate(Trail.Position.Y);
                Sprites.push_back({
                    .SheetIndex = Sheet->second,
                    .ObjectIndex = NoObjectIndex,
                    .Frame = Frame,
                    .X = float(SpriteCoordinate(Trail.Position.X)),
                    .Y = float(GroundY) - Trail.Altitude,
                    .Depth = SpriteDepth(GroundY, false, Class.bInGround, Class.bZShadow),
                    .Blend = FrameBlend(Frame),
                });
            }

            // ObjectDraw at 00431ae0 draws a shot as its ammo class: its shadow on the ground and its body at its altitude, in the pose of its direction and at the frame its age has reached; Invisible classes such as bullets show nothing.
            for (const FProjectile& Shot : Combat->Projectiles)
            {
                const auto Template = Level->ClassObjects.find(Combat->AmmoClasses[Shot.AmmoIndex].Name);
                if (Template == Level->ClassObjects.end() || ParseLevelFloat(Template->second.Properties.Find("Invisible")).value_or(0.f) != 0.f ||
                    Shot.State.Direction >= ObjectDirectionCount)
                {
                    continue;
                }

                const FLevelObject& Class = Template->second;
                const int64_t GroundY = SpriteCoordinate(Shot.State.Position.Y);
                for (const bool bShadow : { true, false })
                {
                    const std::string& Path = bShadow ? Class.ShadowGafPath : Class.GafPath;
                    const int BaseIndex = bShadow ? Class.ShadowIndex : Class.GafIndex;
                    const auto Sheet = Objects->SheetIndices.find(Path);
                    if (Path.empty() || BaseIndex == 0 || Sheet == Objects->SheetIndices.end())
                    {
                        continue;
                    }

                    const int PoseCount = ObjectPoseCount(Class, bShadow);
                    const size_t Animation = size_t(BaseIndex - 1 + (PoseCount > 1 ? Shot.State.Direction / (ObjectDirectionCount / PoseCount) : 0));
                    const std::vector<Gaf::FAnimation>& Animations = Objects->Animations[Sheet->second];
                    const uint32_t FrameNumber = Animation < Animations.size() ? AnimationFrameAt(Animations[Animation], Shot.Age) : 0;
                    if (FrameNumber == 0 || Animations[Animation].Frames[FrameNumber - 1].BitmapIndex == 0)
                    {
                        continue;
                    }

                    const Gaf::FAnimationFrame& Frame = Animations[Animation].Frames[FrameNumber - 1];
                    Sprites.push_back({
                        .SheetIndex = Sheet->second,
                        .ObjectIndex = NoObjectIndex,
                        .bShadow = bShadow,
                        .Frame = Frame,
                        .X = float(SpriteCoordinate(Shot.State.Position.X)),
                        .Y = float(GroundY) - (bShadow ? 0.f : float(Shot.Altitude)),
                        .Depth = SpriteDepth(GroundY, bShadow, Class.bInGround, Class.bZShadow),
                        .Blend = FrameBlend(Frame),
                    });
                }
            }

            if (!Settings.Details.bLowDetails)
            {
                AddDecorSprites(Sprites, Combat->DecorAnimations, *Objects, ViewCellsAround(OriginX, OriginY, *Level));
            }

            std::stable_sort(Sprites.begin(), Sprites.end(), [](const FObjectSprite& A, const FObjectSprite& B) { return SpriteDrawsBefore(A.Depth, B.Depth); });
        }

        // ObjectDraw's fade (object +0x170): an invisible player fades out by one step a frame, down to a quarter of full alpha, and back in once visible again, drawing in mode 3 until the counter is full.
        constexpr float FadeAlphaStep = 0.02f;
        constexpr float MinPlayerAlpha = 0.25f;
        if (Player && Player->bInvisible)
        {
            PlayerFade = std::max(0, PlayerFade - 1);
        }
        else if (PlayerFade < FullFade)
        {
            ++PlayerFade;
        }

        const float PlayerAlpha = std::max(MinPlayerAlpha, float(PlayerFade) * FadeAlphaStep);
        // ObjectDraw at 00431ae0, for the player: the hit mark starts a red glow (session +0x2588 keeps the game clock of the hit) that fades from 125 to nothing over half a second,
        // and while the shield builds up (Shield-up-step, object +0xe4) a green glow pulses once a second up to 50, both added to the body as specular colour.
        if (Player && Combat)
        {
            constexpr uint32_t HitGlowMilliseconds = 500;
            constexpr uint32_t HitGlowShift = 2;
            constexpr double PulseRadiansPerMillisecond = double(6.2831855f) * double(0.001f);
            constexpr double PulseStrength = 50.;
            constexpr uint32_t RedShift = 16;
            constexpr uint32_t GreenShift = 8;
            if (std::exchange(Inventory.bHit, false))
            {
                PlayerHitClock = Combat->Clock;
            }

            uint32_t Red = 0;
            if (PlayerHitClock)
            {
                const uint32_t Since = Combat->Clock - *PlayerHitClock;
                Red = Since < HitGlowMilliseconds ? (HitGlowMilliseconds - Since) >> HitGlowShift : 0;
                PlayerHitClock = Since < HitGlowMilliseconds ? PlayerHitClock : std::nullopt;
            }

            const uint32_t Green = Inventory.ShieldUpStep != 0.f ? uint32_t(std::abs(int32_t(std::sin(double(Combat->Clock) * PulseRadiansPerMillisecond) * PulseStrength))) : 0;
            for (FObjectSprite& Sprite : Sprites)
            {
                if (Sprite.ObjectIndex == PlayerIndex && !Sprite.bShadow)
                {
                    Sprite.Specular = Red << RedShift | Green << GreenShift;
                }
            }
        }

        // Objects created during play (drops, births, blast parts) join the counters, an invisible one from nothing as ObjectActivate starts it.
        const size_t KnownObjects = ObjectFades.size();
        ObjectFades.resize(std::max(KnownObjects, Level->Objects.size()), FullFade + 1);
        for (const FObjectBody& Body : Bodies)
        {
            if (Body.ObjectIndex >= KnownObjects && Body.ObjectIndex < ObjectFades.size() && Body.bInvisible)
            {
                ObjectFades[Body.ObjectIndex] = 0;
            }
        }

        for (const FObjectBody& Body : Bodies)
        {
            int& Fade = ObjectFades[Body.ObjectIndex];
            Fade = Body.bInvisible ? std::max(0, Fade - 1) : Fade < FullFade ? Fade + 1 : Fade;
        }

        // The player's layers from its shadow GAF (AnimInitializeGraphics at 00417b30, kind 0x18), one frame per pose and left out while it fades (ObjectDraw at 00431ae0): the reactor glow under the body and over it while the reactor timer runs, grey as bright as the speed is a share of Thrust.Max, unless Reactor FX is off, and the front light, off while the motor is blocked or with low details.
        if (Player && PlayerFade >= FullFade)
        {
            const auto Shadow = Objects->SheetIndices.find(PlayerObject->ShadowGafPath);
            const auto Body = std::ranges::find_if(Sprites, [&](const FObjectSprite& Sprite) { return Sprite.ObjectIndex == PlayerIndex && !Sprite.bShadow; });
            if (Shadow != Objects->SheetIndices.end() && Body != Sprites.end())
            {
                const std::vector<Gaf::FAnimation>& Animations = Objects->Animations[Shadow->second];
                const FObjectSprite Base = *Body;
                const auto Layer = [&](const size_t Animation, const ESpriteBlend Blend, const uint32_t Diffuse)
                {
                    FObjectSprite Sprite = Base;
                    Sprite.SheetIndex = Shadow->second;
                    const bool bShown = Animation <= Animations.size() && size_t(Player->Pose) <= Animations[Animation - 1].Frames.size();
                    Sprite.Frame = bShown ? Animations[Animation - 1].Frames[size_t(Player->Pose - 1)] : Gaf::FAnimationFrame{};
                    Sprite.Blend = Blend == ESpriteBlend::Opaque ? FrameBlend(Sprite.Frame) : Blend;
                    Sprite.Diffuse = Diffuse;
                    // The light layers set their own colour (ColorReset in ObjectDraw), without the body's glow.
                    Sprite.Specular = 0;
                    return Sprite;
                };

                constexpr size_t GroundGlowAnimation = 3;
                constexpr size_t ReactorGlowAnimation = 4;
                constexpr size_t FrontLightAnimation = 5;
                constexpr double FullGrey = 255.;
                constexpr uint32_t GreyChannels = 0x010101;
                constexpr uint32_t ChannelMask = 0xff;
                const size_t BodyAt = size_t(Body - Sprites.begin());
                std::vector<FObjectSprite> After;
                const bool bGlow = Settings.Details.bReactorFx && Player->ReactorMilliseconds != 0 && Player->Speed > 0.f && PlayerClass->ThrustMax > 0.f;
                const uint32_t Grey = bGlow ? uint32_t(int64_t(double(Player->Speed) * FullGrey / double(PlayerClass->ThrustMax))) & ChannelMask : 0;
                if (bGlow)
                {
                    After.push_back(Layer(ReactorGlowAnimation, ESpriteBlend::Additive, Grey * GreyChannels));
                }

                if (!Inventory.Surprises.bBlockedMotor && !Settings.Details.bLowDetails)
                {
                    After.push_back(Layer(FrontLightAnimation, ESpriteBlend::Opaque, Base.Diffuse));
                }

                Sprites.insert(Sprites.begin() + std::ptrdiff_t(BodyAt) + 1, After.begin(), After.end());
                if (bGlow)
                {
                    Sprites.insert(Sprites.begin() + std::ptrdiff_t(BodyAt), Layer(GroundGlowAnimation, ESpriteBlend::Additive, Grey * GreyChannels));
                }
            }
        }

        // ObjectDraw for the living player under Triple Fire: the spread (object +0x114) moves on by its step each drawn frame, within 0 to 400, and the player is drawn twice first,
        // that far out along the facing six directions round one way and then the other. The body takes draw mode 5, which DrawTexturedPolygon gives half alpha;
        // the shadow and the light layers keep their own modes.
        if (Player && !DeathTimer && Inventory.Surprises.TripleSpread != 0)
        {
            constexpr int32_t MaxSpread = 400;
            constexpr int SpreadDirections = 6;
            constexpr float GhostAlpha = 0.5f;
            FSurpriseState& Surprises = Inventory.Surprises;
            Surprises.TripleSpread = std::clamp(Surprises.TripleSpread + Surprises.TripleSpreadStep, 0, MaxSpread);
            const auto First = std::ranges::find(Sprites, PlayerIndex, &FObjectSprite::ObjectIndex);
            const auto BodySheet = Objects->SheetIndices.find(PlayerObject->GafPath);
            std::vector<FObjectSprite> Ghosts;
            for (const int Turn : { SpreadDirections, -SpreadDirections })
            {
                const FCollisionPoint Offset = WorldFacingOffset(Player->Direction + Turn, float(Surprises.TripleSpread));
                for (auto Sprite = First; Sprite != Sprites.end() && Sprite->ObjectIndex == PlayerIndex; ++Sprite)
                {
                    FObjectSprite Ghost = *Sprite;
                    Ghost.X += Offset.X;
                    Ghost.Y += Offset.Y;
                    Ghost.Alpha = !Sprite->bShadow && BodySheet != Objects->SheetIndices.end() && Sprite->SheetIndex == BodySheet->second ? GhostAlpha : 1.f;
                    Ghosts.push_back(Ghost);
                }
            }

            Sprites.insert(First, Ghosts.begin(), Ghosts.end());
        }

        // ObjectDraw for the player under Time Warp (session +0x21f4) draws time-warp.gaf's animation over it at twice the size, turned clock * 360 * 0.001 degrees, once a second.
        if (Player && !DeathTimer && Combat && Inventory.Surprises.WarpDivisor != 0)
        {
            const auto Last = std::ranges::find(Sprites | std::views::reverse, PlayerIndex, &FObjectSprite::ObjectIndex);
            const std::optional<size_t> Sheet = FindOrLoadSheet(*Objects, Archive, Renderer, "common\\data\\object\\fx\\time-warp.gaf");
            if (Last != Sprites.rend() && Sheet && !Objects->Animations[*Sheet].empty())
            {
                TimeWarpAge += LastStepMilliseconds;
                const Gaf::FAnimation& Played = Objects->Animations[*Sheet].front();
                const uint32_t FrameNumber = AnimationFrameAt(Played, TimeWarpAge);
                constexpr double DegreesPerTurn = double(360.f);
                constexpr double TurnsPerMillisecond = double(0.001f);
                constexpr int64_t FullTurnDegrees = 360;
                constexpr float WarpStretch = 2.f;
                const int64_t Degrees = int64_t(double(Combat->Clock) * DegreesPerTurn * TurnsPerMillisecond) % FullTurnDegrees;
                if (FrameNumber != 0)
                {
                    const Gaf::FAnimationFrame& Frame = Played.Frames[FrameNumber - 1];
                    FObjectSprite Warp = *Last;
                    Warp.SheetIndex = *Sheet;
                    Warp.Frame = Frame;
                    Warp.bShadow = false;
                    Warp.Blend = FrameBlend(Frame);
                    Warp.Stretch = WarpStretch;
                    Warp.Diffuse = 0xffffff;
                    Warp.Specular = 0;
                    Warp.Alpha = 1.f;
                    Warp.Rotation = float(Degrees);
                    Sprites.insert(Last.base(), Warp);
                }
            }
        }
        else
        {
            TimeWarpAge = 0;
        }

        const auto DrawObject = [&](const FObjectSprite& Sprite)
        {
            const Gaf::FAnimationFrame& Frame = Sprite.Frame;
            if (Frame.BitmapIndex == 0 || (Sprite.ObjectIndex != NoObjectIndex && Level->Objects[Sprite.ObjectIndex].bRemoved))
            {
                return;
            }

            // ObjectDraw draws shadows only with the Shadow option, and no part of an Is-detail object with low details.
            const bool bDetailHidden = Settings.Details.bLowDetails && Sprite.ObjectIndex != NoObjectIndex && Level->Objects[Sprite.ObjectIndex].bDetail;
            if ((Sprite.bShadow && !Settings.Details.bShadows) || bDetailHidden)
            {
                return;
            }

            // The hotspot offset is scaled and truncated like the original's __ftol.
            const FSpriteScale Scale = FrameScale(Frame, Sprite.Stretch);
            const float OffsetX = Scale.X != 1.f ? std::trunc(float(Frame.OffsetX) * Scale.X) : float(Frame.OffsetX);
            const float OffsetY = Scale.Y != 1.f ? std::trunc(float(Frame.OffsetY) * Scale.Y) : float(Frame.OffsetY);
            const bool bFadingPlayer = Sprite.ObjectIndex == PlayerIndex && PlayerFade < FullFade;
            // The player's own sprites sit at its exact position, so it holds still against the smoothly following view.
            const float SubX = Player && Sprite.ObjectIndex == PlayerIndex ? Player->Position.X - float(SpriteCoordinate(Player->Position.X)) : 0.f;
            const float SubY = Player && Sprite.ObjectIndex == PlayerIndex ? Player->Position.Y - float(SpriteCoordinate(Player->Position.Y)) : 0.f;
            const float X = Sprite.X + SubX - float(OriginX);
            const float Y = Sprite.Y + SubY - float(OriginY);
            const int ObjectFade = Sprite.ObjectIndex < ObjectFades.size() && Sprite.ObjectIndex != PlayerIndex ? ObjectFades[Sprite.ObjectIndex] : FullFade;
            if (ObjectFade == 0)
            {
                return;
            }

            // ObjectDraw drops a fading object's shadow, lights and overlays and draws only its body by alpha; a shadow by alpha would show as a light blob.
            const bool bFadingObject = ObjectFade < FullFade;
            if ((bFadingPlayer || bFadingObject) && (Sprite.bShadow || Sprite.bGeneratorLight))
            {
                return;
            }

            // DrawAnimationFrame at 0045eab0: a frame's event flag 4 sets the diffuse colour to the event value, scaled by the colour the draw passes.
            // The player's light layers fade by pose this way.
            constexpr uint32_t DiffuseEventFlag = 4;
            constexpr uint32_t ColorMask = 0xffffff;
            const uint32_t Diffuse = (Frame.EventFlags & DiffuseEventFlag) != 0 ? ModulateColor(uint32_t(Frame.EventValue) & ColorMask, Sprite.Diffuse) : Sprite.Diffuse;
            Renderer.DrawSprite(Objects->Sheets[Sprite.SheetIndex], Frame.BitmapIndex - 1, X + OffsetX, Y + OffsetY,
                Frame.bMirrorX, Frame.bMirrorY, bFadingPlayer || bFadingObject || Sprite.Alpha < 1.f ? ESpriteBlend::Alpha : Sprite.Blend, Scale.X, Scale.Y, UINT32_MAX, Diffuse,
                Sprite.Specular, bFadingPlayer ? PlayerAlpha : bFadingObject ? float(ObjectFade) * FadeAlphaStep : Sprite.Alpha, Sprite.Rotation, X, Y);
        };

        const auto DrawMapRow = [&](const int64_t Row, const std::optional<int32_t> Depth)
        {
            if (Row < FirstY || Row >= EndY)
            {
                return;
            }

            // LevelDrawTerrainRow at 0041fd40 leaves the first two planes in the background cache.
            for (uint32_t Layer = Depth ? FirstOccludingMapLayer : 0; Layer < Level->LayerCount; ++Layer)
            {
                const uint32_t* const Cells = Level->Map.data() + size_t{ Layer } * Level->GridWidth * Level->GridHeight;
                for (uint32_t X = FirstX; X < EndX; ++X)
                {
                    const uint32_t Block = Cells[size_t(Row) * Level->GridWidth + X];
                    if (Block != 0 && (!Depth || Level->BlockDepths[Block - 1] == *Depth))
                    {
                        Renderer.DrawSprite(Blocks, Block - 1, float(int(X * BlockWidth) - OriginX), float(Row * BlockHeight - OriginY));
                    }
                }
            }
        };

        std::array<size_t, SpriteDepthLayerCount> NextSprite{};
        const auto FlushSprites = [&](const int64_t Threshold, const int64_t Layer)
        {
            size_t& Next = NextSprite[size_t(Layer)];
            for (; Next < Sprites.size(); ++Next)
            {
                const FObjectSprite& Sprite = Sprites[Next];
                if ((Sprite.Depth & SpriteDepthLayerMask) != Layer)
                {
                    continue;
                }

                if (Sprite.Depth >= Threshold)
                {
                    break;
                }

                DrawObject(Sprite);
            }
        };

        for (uint32_t Y = FirstY; Y < EndY; ++Y)
        {
            DrawMapRow(Y, std::nullopt);
        }

        constexpr int64_t FinalThreshold = std::numeric_limits<int64_t>::max();
        FlushSprites(FinalThreshold, InGroundDepthLayer);
        // LevelCompositeSprites at 00420070 interleaves five terrain depths with shadows and bodies.
        for (int64_t Row = FirstY; Row < int64_t(EndY) + MaxTerrainDepth; ++Row)
        {
            for (int32_t Depth = MaxTerrainDepth; Depth >= 0; --Depth)
            {
                DrawMapRow(Row - Depth, Depth);
            }

            const int64_t Threshold = (Row + 1) * BlockHeight * SpriteDepthLayerCount;
            for (const int64_t Layer : { ShadowDepthLayer, MiddleDepthLayer, BodyDepthLayer })
            {
                FlushSprites(Threshold, Layer);
            }
        }

        for (const int64_t Layer : { ShadowDepthLayer, MiddleDepthLayer, BodyDepthLayer })
        {
            FlushSprites(FinalThreshold, Layer);
        }

        // Darken (SurpriseStart at 0041c390, session +0x20d0 bit 0x20): EngineRunLevel draws the level only in a 376x309 window around the player, black elsewhere, and stretches darkzone.gaf over the window's four quarters, mirrored outward.
        // Then it draws the player and the Is-light objects again over the dark.
        if (Player && Inventory.Surprises.Active == ESurprise::Darken)
        {
            DrawDarkness(*Player, OriginX, OriginY);
            for (const FObjectSprite& Sprite : Sprites)
            {
                if (!Sprite.bShadow && (Sprite.ObjectIndex == PlayerIndex || (Sprite.ObjectIndex < LightObjects.size() && LightObjects[Sprite.ObjectIndex])))
                {
                    DrawObject(Sprite);
                }
            }
        }

        const auto DrawHud = [&](const std::span<const FHudSprite> HudSprites)
        {
            for (const FHudSprite& Hud : HudSprites)
            {
                const FSpriteSheet& Sheet = Hud.Sheet == EHudSheet::Panel    ? PanelSheet
                                            : Hud.Sheet == EHudSheet::VPanel ? VPanelSheet
                                            : Hud.Sheet == EHudSheet::Bonus  ? BonusSheet
                                            : Hud.Sheet == EHudSheet::Icons  ? IconSheet
                                            : Hud.Sheet == EHudSheet::Surprise ? SurpriseSheet
                                                                             : ColorSheet;
                DrawHudSprite(Renderer, Sheet, Hud);
            }
        };

        Renderer.SetViewShift(0.f, 0.f);
        // The messages' draw pass comes after the objects and before the panel, with the last step; the frame that opens the inventory or the help skips it.
        if (Panel && !bInventoryPending && !bHelpPending)
        {
            std::vector<FHudSprite> MessageSprites;
            const FMessages::FDraw DrawMessage = [&](const FMessage& Message, const int32_t X, const int32_t Y, const std::string_view Text)
            {
                Panel->DrawMessage(MessageSprites, Message, X, Y, Text);
            };

            Messages.Update(int32_t(DrawStepMilliseconds), OriginX, OriginY, &DrawMessage);
            DrawHud(MessageSprites);
        }

        if (Panel && !PageText.empty())
        {
            DrawHud(Panel->DrawShade(int(ScreenWidth), int(ScreenHeight)));
        }

        if (Panel && Player)
        {
            const std::vector<FRadarDot> Radar = FindRadarDots(*Level, Bodies, Player->Position, PlayerIndex, int(ScreenHeight));
            DrawHud(Panel->Draw(PanelValues(), Radar, int(ScreenWidth), int(ScreenHeight), Combat ? Combat->MiscRandom : NoMiscRandom));
            Panel->PostWarnings(PanelValues(), Messages);
            PayForMap();
            // PanelUpdate with HUD Green Info: while locked, one of four warnings by the game clock, held ten seconds; with the bars showing a shield at 1% or less, Shield Low, held fifteen.
            if (Settings.Details.bGreenInfo && !DeathTimer)
            {
                const FPanelValues Values = PanelValues();
                if (Values.bLocked)
                {
                    constexpr std::array LockVoices = { EVoice::Warning, EVoice::WatchOut, EVoice::TakeCare, EVoice::Locked };
                    constexpr uint32_t LockVoiceMask = 3;
                    constexpr uint32_t LockVoiceHold = 10000;
                    QueueVoice(LockVoices[GetVoiceClock() & LockVoiceMask], 0, VoiceDuration, LockVoiceHold);
                }

                constexpr int BarsMode = 2;
                constexpr float ShieldLowRatio = 0.01f;
                constexpr uint32_t ShieldLowHold = 15000;
                if (Panel->GetMode() >= BarsMode && Values.ShieldMax != 0.f && Values.Shield / Values.ShieldMax <= ShieldLowRatio && 0.f < Inventory.Energy)
                {
                    QueueVoice(EVoice::ShieldLow, 0, VoiceDuration, ShieldLowHold);
                }
            }
        }

        if (GameAudio && (FrameSteps == 0 || FrameFullUpdates != 0))
        {
            GameAudio->UpdateVoices();
        }

        // PanelDrawBigRadar (004362a0) after the panel: the map, then icons scaled from the level's size, the player's (animation 21) and every lift's (23, lift) and saving plot's (25, saveuk), each list from its last.
        if (bMapShown && MapSheet && Panel && Player)
        {
            constexpr size_t PlayerIcon = 21;
            constexpr size_t LiftIcon = 23;
            constexpr size_t SavingIcon = 25;
            Renderer.DrawSprite(*MapSheet, 0, 0.f, 0.f);
            const double ScaleX = double(ScreenWidth) / double(Level->GridWidth * BlockWidth);
            const double ScaleY = double(ScreenHeight) / double(Level->GridHeight * BlockHeight);
            const auto Icon = [&](const size_t Animation, const float X, const float Y)
            {
                if (const std::optional<FHudSprite> Sprite = Panel->DrawAnimation(Animation, float(TruncateLow(double(X) * ScaleX)), float(TruncateLow(double(Y) * ScaleY))))
                {
                    DrawHud(std::span(&*Sprite, 1));
                }
            };

            Icon(PlayerIcon, Player->Position.X, Player->Position.Y);
            for (const FLevelObject& Object : Level->Objects | std::views::reverse)
            {
                if (Object.SubType == "lift")
                {
                    Icon(LiftIcon, Object.X, Object.Y);
                }
            }

            for (const FSavingPlot& Area : SavingPlots | std::views::reverse)
            {
                if (Area.Plot)
                {
                    Icon(SavingIcon, Level->Objects[*Area.Plot].X, Level->Objects[*Area.Plot].Y);
                }
            }
        }

        // EngineRunLevel at 0043fe5b, after the panel and the map: while the living player's sprite centre lies under terrain (FUN_00420200), the arrow marks it,
        // 32 pixels above its ground position and turned by its direction, over everything else. The original draws it over its map too; the port leaves it out while the map is open.
        if (Player && HiddenArrow && HiddenArrow->BitmapIndex != 0 && Inventory.Energy > 0.f && !bMapShown)
        {
            const auto Body = std::ranges::find_if(Sprites, [&](const FObjectSprite& Sprite) { return Sprite.ObjectIndex == PlayerIndex && !Sprite.bShadow && Sprite.Frame.BitmapIndex != 0; });
            const std::vector<FSpriteFrame>* const BodyFrames = Body != Sprites.end() ? &Objects->Sheets[Body->SheetIndex].Frames : nullptr;
            if (BodyFrames && Body->Frame.BitmapIndex <= BodyFrames->size())
            {
                const FSpriteFrame& Bitmap = (*BodyFrames)[Body->Frame.BitmapIndex - 1];
                const int32_t HalfWidth = int32_t(Bitmap.Width / 2);
                const int32_t HalfHeight = int32_t(Bitmap.Height / 2);
                const int32_t CentreX = int32_t(Body->X) + Body->Frame.OffsetX + (Body->Frame.bMirrorX ? -Bitmap.TrimX - HalfWidth : Bitmap.TrimX + HalfWidth);
                const int32_t CentreY = int32_t(Body->Y) + Body->Frame.OffsetY + (Body->Frame.bMirrorY ? -Bitmap.TrimY - HalfHeight : Bitmap.TrimY + HalfHeight);
                if (IsHiddenByTerrain(*Level, SeeThroughBlocks, CentreX, CentreY))
                {
                    constexpr float ArrowRise = 32.f;
                    constexpr int ArrowTurnBase = 39;
                    constexpr int DegreesPerDirection = 15;
                    const FLevelObject& Object = Level->Objects[PlayerIndex];
                    // At the player's exact place in the view, as its sprites are drawn, rather than the original's whole pixel.
                    const float X = Object.X - float(CameraX);
                    const float Y = Object.Y - float(CameraY) - ArrowRise;
                    // The frame's event flag 4 colours it, dark red over its additive white.
                    constexpr uint32_t DiffuseEventFlag = 4;
                    constexpr uint32_t ColorMask = 0xffffff;
                    const Gaf::FAnimationFrame& Frame = *HiddenArrow;
                    const uint32_t Diffuse = (Frame.EventFlags & DiffuseEventFlag) != 0 ? uint32_t(Frame.EventValue) & ColorMask : ColorMask;
                    Renderer.DrawSprite(BonusSheet, Frame.BitmapIndex - 1, X + float(Frame.OffsetX), Y + float(Frame.OffsetY), Frame.bMirrorX, Frame.bMirrorY, FrameBlend(Frame), 1.f, 1.f,
                        UINT32_MAX, Diffuse, 0, 1.f, float((ArrowTurnBase - Player->Direction) * DegreesPerDirection), X, Y);
                }
            }
        }

        if (Panel && !PageText.empty())
        {
            constexpr size_t PageFont = 3;
            DrawHud(Panel->DrawTypedPage(PageFont, PageText, PageTyped, int(ScreenWidth), int(ScreenHeight)));
        }

        if (DeathTimer && FailedGaf && FailedGaf->Animations.size() >= 2)
        {
            if (!FailedSheet)
            {
                FailedSheet = Renderer.CreateSpriteSheet(FailedGaf->Bitmaps);
            }

            const float CentreX = float(int32_t(ScreenWidth) >> 1);
            const float CentreY = float(int32_t(ScreenHeight) >> 1);
            for (const size_t Animation : { size_t(1), size_t(0) })
            {
                if (!FailedGaf->Animations[Animation].Frames.empty())
                {
                    DrawHudSprite(Renderer, *FailedSheet, { .Frame = FailedGaf->Animations[Animation].Frames.front(), .X = CentreX, .Y = CentreY });
                }
            }
        }

        if (Sight && Player)
        {
            if (!SightSheet)
            {
                SightSheet = Renderer.CreateSpriteSheet(SightGaf->Bitmaps);
            }

            UpdateAnimation(SightPlayback, *Sight, int32_t(DrawStepMilliseconds));
            const uint32_t Frame = SightPlayback.bEnded ? 0 : SightPlayback.Frame;
            // Full while the mouse moves, then fading out once it has been still for a while.
            constexpr uint32_t SightIdleMilliseconds = 3000;
            constexpr uint32_t SightFadeMilliseconds = 500;
            const uint32_t Still = ClockMilliseconds() - MouseMovedAt;
            const float Shown = !bMouseSteers || Still >= SightIdleMilliseconds + SightFadeMilliseconds ? 0.f
                              : Still <= SightIdleMilliseconds                                         ? 1.f
                                                                                                       : 1.f - float(Still - SightIdleMilliseconds) / float(SightFadeMilliseconds);
            if (Frame >= 1 && Frame <= Sight->Frames.size() && SightPosition && Shown > 0.f)
            {
                // An additive sight fades by darkening; any other by its alpha.
                const Gaf::FAnimationFrame& SightFrame = Sight->Frames[Frame - 1];
                const bool bAdditive = FrameBlend(SightFrame) == ESpriteBlend::Additive;
                constexpr float FullChannel = 255.f;
                const uint32_t Channel = uint32_t(FullChannel * Shown);
                DrawHudSprite(Renderer, *SightSheet, {
                    .Frame = SightFrame,
                    .X = float(SightPosition->first),
                    .Y = float(SightPosition->second),
                    .Diffuse = bAdditive ? Channel << 16 | Channel << 8 | Channel : 0xffffff,
                    .Alpha = bAdditive ? 1.f : Shown,
                });
            }
        }

        // EngineRunLevel draws the panel help last.
        if (bPanelHelp && Panel)
        {
            DrawHud(Panel->DrawHelp(int(ScreenWidth), int(ScreenHeight)));
        }

        if (bPaused && PauseGaf && !PauseGaf->Animations.empty() && !PauseGaf->Animations.front().Frames.empty())
        {
            constexpr uint32_t PauseDrawMode = 7;
            if (!PauseSheet)
            {
                PauseSheet = Renderer.CreateSpriteSheet(PauseGaf->Bitmaps);
            }

            Gaf::FAnimationFrame Frame = PauseGaf->Animations.front().Frames.front();
            Frame.DrawFlags = PauseDrawMode;
            if (Frame.BitmapIndex != 0 && Frame.BitmapIndex <= PauseGaf->Bitmaps.size())
            {
                const Gaf::FFrame& Bitmap = PauseGaf->Bitmaps[Frame.BitmapIndex - 1];
                const float X = float((int32_t(ScreenWidth) - int32_t(Bitmap.Width)) / 2 - Bitmap.TrimX);
                const float Y = float((int32_t(ScreenHeight) - int32_t(Bitmap.Height)) / 2 - Bitmap.TrimY);
                Renderer.DrawSprite(*PauseSheet, Frame.BitmapIndex - 1, X, Y, false, false, FrameBlend(Frame));
            }
        }

        // The level's fade in after the game menu: each step darkens by a quarter less, the ramp (step - 4) * 255 / 4 on its own, or without Gamma FX the rows at or past the step in every four turned black.
        // MenuGame then gives the ramp the user's gamma back (FUN_00420990). A lift's departure runs the same steps the other way, a quarter darker each.
        if (MenuFadeStep < MenuFadeSteps || LiftFadeStep)
        {
            constexpr int FadeQuarters = 4;
            const int DarkQuarters = LiftFadeStep ? std::min(*LiftFadeStep + 1, FadeQuarters) : FadeQuarters - MenuFadeStep;
            if (Settings.Details.bGammaFx)
            {
                const int32_t Ramp = -DarkQuarters * 0xff / FadeQuarters;
                Renderer.SetGamma({ Ramp, Ramp, Ramp });
            }
            else
            {
                if (!WhiteSheet)
                {
                    constexpr uint16_t White = 0x7fff;
                    WhiteSheet = Renderer.CreateSpriteSheet({ Gaf::FFrame{ .Width = 1, .Height = 1, .Pixels = { White } } });
                }

                constexpr uint32_t Black = 0;
                for (int Row = 0; Row < int(ScreenHeight); ++Row)
                {
                    if (Row % FadeQuarters >= FadeQuarters - DarkQuarters)
                    {
                        Renderer.DrawSprite(*WhiteSheet, 0, 0.f, float(Row), false, false, ESpriteBlend::Opaque, float(ScreenWidth), 1.f, UINT32_MAX, Black);
                    }
                }
            }

            // FUN_00469780 waits 50 ms between steps with Gamma FX and 25 without.
            constexpr uint32_t GammaFadeStepMilliseconds = 50;
            constexpr uint32_t LineFadeStepMilliseconds = 25;
            const uint32_t FadeStepMilliseconds = Settings.Details.bGammaFx ? GammaFadeStepMilliseconds : LineFadeStepMilliseconds;
            if (!LiftFadeStep && ClockMilliseconds() - MenuFadeTime >= FadeStepMilliseconds)
            {
                MenuFadeTime = ClockMilliseconds();
                if (++MenuFadeStep == MenuFadeSteps)
                {
                    Renderer.ResetGamma();
                }
            }
        }

        // SurpriseStart (0041c390) with Gamma FX keeps the ramp and sets the user's gamma as Darken starts; SurpriseEnd (0041cd10) puts the kept ramp back.
        if (const bool bDark = Inventory.Surprises.Active == ESurprise::Darken; bDark != bWasDark && Settings.Details.bGammaFx)
        {
            if (bDark)
            {
                DarkenRamp = Renderer.GetGamma();
                Renderer.SetGamma(Renderer.GetUserGamma());
            }
            else if (DarkenRamp)
            {
                Renderer.SetGamma(*DarkenRamp);
            }
        }

        bWasDark = Inventory.Surprises.Active == ESurprise::Darken;
        // During the finale (FUN_00445dd0) the ramp goes white for each flash and back to the user's gamma; for the last 2.5 seconds FUN_00446060 fades it from white to black along ln(e - t (e - 1) / 2500).
        if (Settings.Details.bGammaFx && FinaleTimer > 0)
        {
            if (FinaleTimer >= FinaleFadeMilliseconds)
            {
                constexpr int32_t White = 0xff;
                Renderer.SetGamma(bFinaleFlash ? std::array{ White, White, White } : Renderer.GetUserGamma());
                bFinaleFlash = false;
            }
            else
            {
                constexpr double E = 2.718281828459045;
                constexpr double FadeRate = 0.0004;
                constexpr double FadeSpan = 0x1fe;
                constexpr int32_t FadeOffset = 0xff;
                const double Elapsed = double(FinaleFadeMilliseconds - FinaleTimer);
                const int32_t Ramp = TruncateLow(FadeSpan * std::log(E - Elapsed * (E - 1.) * FadeRate)) - FadeOffset;
                Renderer.SetGamma({ Ramp, Ramp, Ramp });
            }
        }

        // EngineRunLevel with Gamma FX, while no lift takes the player and on a frame with an offset set: a living player's ramp is the user's gamma plus the offsets, which then step one toward zero,
        // and once all three are zero the ramp is the user's gamma again; Darken leaves both alone. A dead player's ramp is the offsets alone, which stay.
        else if (std::array<int32_t, 3>& Gamma = Inventory.Surprises.Gamma;
                 Settings.Details.bGammaFx && !NextLevel && MenuFadeStep == MenuFadeSteps && std::ranges::any_of(Gamma, [](const int32_t Channel) { return Channel != 0; }))
        {
            if (Inventory.Energy <= 0.f)
            {
                Renderer.SetGamma(Gamma);
            }
            else if (Inventory.Surprises.Active != ESurprise::Darken)
            {
                const std::array<int32_t, 3>& User = Renderer.GetUserGamma();
                Renderer.SetGamma({ Gamma[0] + User[0], Gamma[1] + User[1], Gamma[2] + User[2] });
                for (int32_t& Channel : Gamma)
                {
                    Channel -= Channel > 0 ? 1 : Channel < 0 ? -1 : 0;
                }

                if (std::ranges::all_of(Gamma, [](const int32_t Channel) { return Channel == 0; }))
                {
                    Renderer.ResetGamma();
                }
            }
        }

        // The next frame shows an opened screen over this one; a save's thumbnail takes the copy first.
        const bool bScreenCapture = (bInventoryPending || bHelpPending) && !PendingSave;
        if (bScreenCapture)
        {
            Renderer.RequestCapture(uint32_t(ScreenWidth), uint32_t(ScreenHeight));
        }

        Renderer.EndFrame();
        if (PendingSave)
        {
            const std::optional<std::vector<uint16_t>> Thumbnail = Renderer.TakeCapture();
            WriteCurrentSession(false, *PendingSave, Thumbnail ? std::span<const uint16_t>(*Thumbnail) : std::span<const uint16_t>());
            PendingSave.reset();
        }

        if (bScreenCapture)
        {
            // EngineRunLevel takes the inventory first; its loop leaves the bit set until it closes.
            const std::optional<std::vector<uint16_t>> Backdrop = Renderer.TakeCapture();
            if (std::exchange(bInventoryPending, false))
            {
                RunInfoScreen(false, Backdrop);
            }

            if (std::exchange(bHelpPending, false))
            {
                RunInfoScreen(true, Backdrop);
            }

            // PgPoll(0x1e000) as a screen closes: its time is not game time, and the keys it took start over.
            bEscapeDown = ActionDown(EAction::Menu);
            bHelpKeyDown = ActionDown(EAction::Help);
            bInventoryKeyDown = ActionDown(EAction::Inventory);
            Clock = FFrameClock(FramePeriod);
            Clock.Poll(ClockMilliseconds());
        }

        // EngineRunLevel ends the game after a starred lift: the registered game's two ending pages over theend.tga (FUN_00402890), then the score table and the menu.
        if (NextLevel && NextLevel->starts_with('*'))
        {
            // The finale's fade leaves the ramp black; ShowNetworkFailure (00446120) starts by setting the user's gamma (GammaSet at 0045ffc0), and the pages keep it.
            Renderer.ResetGamma();
            if (bShowNetworkFailure && Panel)
            {
                ShowNetworkFailure(Window, Renderer, *Panel);
            }

            if (GameAudio)
            {
                GameAudio->PlayFade();
            }

            constexpr int32_t FirstPageLeft = 0x46;
            constexpr int32_t SecondPageLeft = 0x8c;
            if (Panel)
            {
                ShowTextPage(Window, Renderer, Archive, *Panel, "common\\data\\extra\\theend.tga", std::format("common\\data\\extra\\theend-{}.txt", TextSuffix()), FirstPageLeft);
                ShowTextPage(Window, Renderer, Archive, *Panel, "common\\data\\extra\\theend.tga", std::format("common\\data\\extra\\theend-{}-2.txt", TextSuffix()), SecondPageLeft);
            }

            ShowFinalScore();

            return FLevelEnd{ .Kind = ELevelEnd::Menu };
        }

        // The level ends once the frame in which the player took a lift has faded to black.
        if (NextLevel && Player && PlayerObject)
        {
            constexpr int FadeQuarters = 4;
            constexpr uint32_t GammaFadeStepMilliseconds = 50;
            constexpr uint32_t LineFadeStepMilliseconds = 25;
            if (!LiftFadeStep)
            {
                LiftFadeStep = 0;
                MenuFadeTime = ClockMilliseconds();
            }
            else if (ClockMilliseconds() - MenuFadeTime >= (Settings.Details.bGammaFx ? GammaFadeStepMilliseconds : LineFadeStepMilliseconds))
            {
                MenuFadeTime = ClockMilliseconds();
                ++*LiftFadeStep;
            }

            if (*LiftFadeStep >= FadeQuarters)
            {
                Carried = CarriedNow();
                return FLevelEnd{ .Kind = ELevelEnd::Lift, .NextLevel = *NextLevel };
            }
        }
    }

    return FLevelEnd{};
}

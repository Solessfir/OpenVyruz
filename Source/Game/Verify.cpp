#include "Game/Verify.h"

#include "Game/Collision.h"
#include "Game/Engine.h"
#include "Game/Misc.h"
#include "Game/Panel.h"
#include "Pg/Font.h"
#include "Pg/Sound.h"
#include "Pg/Tga.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <format>
#include <ranges>
#include <unordered_map>
#include <utility>

int ObjectPoseCount(const FLevelObject& Object, const bool bShadow)
{
    if (Object.SubType == "spider" || (!bShadow && Object.SubType == "heli"))
    {
        return FourWayDirectionCount;
    }

    return !bShadow && Object.bDirectional ? ObjectDirectionCount : 1;
}

size_t ObjectAnimationIndex(const FLevelObject& Object, const bool bShadow)
{
    const int PoseCount = ObjectPoseCount(Object, bShadow);
    const int Direction = Object.Direction < ObjectDirectionCount ? Object.Direction : 0;
    // HeliSelectBodyPose at 004334e0 picks a heli's animation by speed rather than facing; the facing selects the frame instead.
    const int Offset = PoseCount > 1 && Object.SubType != "heli" ? Direction / (ObjectDirectionCount / PoseCount) : 0;
    return size_t((bShadow ? Object.ShadowIndex : Object.GafIndex) - 1 + Offset);
}

bool IsSupportedDrawMode(const uint32_t Flags)
{
    const uint32_t Mode = Flags & AnimationBlendMask;
    return Mode == 0 || Mode == AdditiveDrawMode || Mode == InverseSourceDrawMode;
}

std::optional<FObjectGaf> DecodeObjectGaf(const std::span<const uint8_t> File)
{
    std::optional<std::vector<Gaf::FFrame>> Bitmaps = Gaf::LoadFrames(File);
    if (!Bitmaps)
    {
        return std::nullopt;
    }

    std::optional<std::vector<Gaf::FAnimation>> Animations = Gaf::LoadAnimations(File, Bitmaps->size());
    if (!Animations)
    {
        return std::nullopt;
    }

    return FObjectGaf{ .Bitmaps = std::move(*Bitmaps), .Animations = std::move(*Animations) };
}

std::optional<FObjectGaf> LoadObjectGaf(FResourceArchive& Archive, const std::string_view Path)
{
    const std::optional<std::vector<uint8_t>> File = Archive.Read(Path);
    if (!File)
    {
        return std::nullopt;
    }

    return DecodeObjectGaf(*File);
}

// Decodes every .gaf in the archive; any failure means the loader or format notes are wrong.
int VerifyGafs(FResourceArchive& Archive)
{
    int Decoded = 0;
    int Failed = 0;
    size_t FrameCount = 0;
    int Images = 0;
    int Sounds = 0;
    size_t SoundEvents = 0;
    size_t SilentEvents = 0;
    for (const std::string& Name : Archive.GetNames())
    {
        if (Name.ends_with(".wav"))
        {
            const std::optional<std::vector<uint8_t>> File = Archive.Read(Name);
            if (!File || !Sound::DecodeWav(*File))
            {
                std::printf("FAIL %s\n", Name.c_str());
                ++Failed;
                continue;
            }

            ++Sounds;
            continue;
        }

        // The story and ending screens' Targa images decode as well.
        if (Name.ends_with(".tga"))
        {
            const std::optional<std::vector<uint8_t>> File = Archive.Read(Name);
            if (!File || !LoadTga(*File))
            {
                std::printf("FAIL %s\n", Name.c_str());
                ++Failed;
                continue;
            }

            ++Images;
            continue;
        }

        if (!Name.ends_with(".gaf"))
        {
            continue;
        }

        const std::optional<FObjectGaf> Gaf = LoadObjectGaf(Archive, Name);
        if (!Gaf)
        {
            std::printf("FAIL %s\n", Name.c_str());
            ++Failed;
            continue;
        }

        // A frame with a sound event (flag 1) plays its GAF's SMP_ sample by event value; AnimationFrameSound (0045ea70) skips a zero value or a missing sample, which panel.gaf, v-panel.gaf and circular-fx.gaf have.
        constexpr uint32_t SoundEventFlag = 1;
        for (const Gaf::FAnimation& Animation : Gaf->Animations)
        {
            for (const Gaf::FAnimationFrame& Frame : Animation.Frames)
            {
                const bool bPlays = Animation.Samples && Frame.EventValue >= 1 && Frame.EventValue <= Animation.Samples->size();
                SoundEvents += (Frame.EventFlags & SoundEventFlag) != 0 && bPlays ? 1 : 0;
                SilentEvents += (Frame.EventFlags & SoundEventFlag) != 0 && !bPlays ? 1 : 0;
            }
        }

        ++Decoded;
        FrameCount += Gaf->Bitmaps.size();
    }

    std::printf("GAF: %d decoded (%zu frames, %zu sound events, %zu silent), %d TGA images and %d WAV sounds, %d failed\n", Decoded, FrameCount, SoundEvents, SilentEvents, Images,
        Sounds, Failed);
    return Failed == 0 ? 0 : 1;
}

// Loads every level in the archive plus the animated map GAFs its .3DX references.
int VerifyLevels(FResourceArchive& Archive)
{
    int Loaded = 0;
    int Failed = 0;
    std::unordered_map<std::string, std::vector<Gaf::FAnimation>> CheckedGafs;
    for (const std::string& Name : Archive.GetNames())
    {
        if (!Name.ends_with(".3do"))
        {
            continue;
        }

        const std::string LevelPath = Name.substr(0, Name.size() - 4);
        const std::expected<FLevel, std::string> Level = LoadLevel(Archive, LevelPath);
        if (!Level)
        {
            std::printf("FAIL %s: %s\n", LevelPath.c_str(), Level.error().c_str());
            ++Failed;
            continue;
        }

        bool bGafsOk = true;
        for (const FLevelObject& Object : Level->Objects)
        {
            for (const std::string* const Path : { &Object.GafPath, &Object.ShadowGafPath })
            {
                if (!Path->empty() && !CheckedGafs.contains(*Path))
                {
                    std::optional<FObjectGaf> Gaf = LoadObjectGaf(Archive, *Path);
                    if (!Gaf)
                    {
                        std::printf("FAIL %s: object GAF %s\n", LevelPath.c_str(), Path->c_str());
                        bGafsOk = false;
                    }
                    else
                    {
                        CheckedGafs.emplace(*Path, std::move(Gaf->Animations));
                    }
                }

                const int BaseIndex = Path == &Object.GafPath ? Object.GafIndex : Object.ShadowIndex;
                const bool bShadow = Path == &Object.ShadowGafPath;
                const int PoseCount = ObjectPoseCount(Object, bShadow);
                if (BaseIndex > 0 && CheckedGafs.contains(*Path))
                {
                    const auto& Animations = CheckedGafs.at(*Path);
                    if (size_t(BaseIndex - 1 + PoseCount) > Animations.size())
                    {
                        std::printf("FAIL %s: animation range for %s in %s\n", LevelPath.c_str(), Object.ClassName.c_str(), Path->c_str());
                        bGafsOk = false;
                        continue;
                    }

                    const auto& Frames = Animations[ObjectAnimationIndex(Object, bShadow)].Frames;
                    if (!Frames.empty() && Frames.front().BitmapIndex != 0 && !IsSupportedDrawMode(Frames.front().DrawFlags))
                    {
                        std::printf("FAIL %s: sprite blend for %s in %s\n", LevelPath.c_str(), Object.ClassName.c_str(), Path->c_str());
                        bGafsOk = false;
                    }
                }
            }
        }

        for (const std::string& GafPath : Level->AnimGafs)
        {
            const std::optional<std::vector<uint8_t>> File = Archive.Read(GafPath);
            if (!File || !Gaf::LoadFrames(*File))
            {
                std::printf("FAIL %s: animated map GAF %s\n", LevelPath.c_str(), GafPath.c_str());
                bGafsOk = false;
            }
        }

        if (!bGafsOk)
        {
            ++Failed;
            continue;
        }

        const std::expected<FTerrainCollision, std::string> Terrain = BuildTerrainCollision(*Level);
        if (!Terrain)
        {
            std::printf("FAIL %s: %s\n", LevelPath.c_str(), Terrain.error().c_str());
            ++Failed;
            continue;
        }

        // Patrollers find their path by TYPE Patrol Path-ID (FUN_0042e910); one without a matching path never starts patrolling.
        size_t Patrollers = 0;
        size_t Unrouted = 0;
        bool bBehavioursOk = true;
        for (const FLevelObject& Object : Level->Objects)
        {
            const auto Patrol = std::ranges::find_if(Object.Properties.Children, [](const FLevelPropertyBlock& Block) { return Block.Kind == "TYPE" && Block.Name == "Patrol"; });
            const std::optional<uint32_t> Behaviour = ParseBehaviour(Object.Behaviour);
            if (!Behaviour)
            {
                std::printf("FAIL %s: behaviour '%s' of %s\n", LevelPath.c_str(), Object.Behaviour.c_str(), Object.ClassName.c_str());
                bBehavioursOk = false;
            }

            if (!Behaviour || (*Behaviour & BehaviourMovementMask) != BehaviourPatrol || Patrol == Object.Properties.Children.end())
            {
                continue;
            }

            ++Patrollers;
            const std::optional<float> Id = ParseLevelFloat(Patrol->Find("Path-ID"));
            const auto Path = std::ranges::find(Level->PatrolPaths, Id ? int(*Id) : 0, &FPatrolPath::Id);
            Unrouted += Path == Level->PatrolPaths.end() || Path->Points.empty() ? 1 : 0;
        }

        if (!bBehavioursOk)
        {
            ++Failed;
            continue;
        }

        // Index 0 is the unused placeholder; any other untyped descriptor never reaches a .3DI slot.
        const ptrdiff_t Untyped = std::ranges::count(Level->TileTypes, ETerrain::None) - 1;
        std::printf("%-16s %ux%u, %u layers, %zu blocks, %zu tile types (%td untyped), %zu objects, %zu collision shapes, %u missing tile refs, %zu patrol paths, "
            "%zu patrollers (%zu without a path), \"%s\"\n",
            LevelPath.c_str(), Level->GridWidth, Level->GridHeight, Level->LayerCount, Level->Blocks.size(), Level->TileTypes.size() - 1, Untyped,
            Level->Objects.size(), Terrain->GetShapes().size(), Level->MissingTileRefs, Level->PatrolPaths.size(), Patrollers, Unrouted, Level->Name.c_str());
        ++Loaded;
    }

    std::printf("Levels: %d loaded, %d failed\n", Loaded, Failed);
    return Failed == 0 && Loaded > 0 ? 0 : 1;
}

// The first level's page names the default keys to fire and to move, each in a block of three lines (the keyboard's, the mouse's and the joypad's) that name them after " : ".
// The original prints the page as it is; the port names the keys bound now in each line whose bindings are no longer the original's defaults, and keeps the page's words otherwise.
std::string NameBoundKeys(std::string Page, const FKeyBindings& Bindings)
{
    constexpr size_t BlockLines = 3;
    constexpr std::array<EInputDevice, BlockLines> Devices{ EInputDevice::Keyboard, EInputDevice::Mouse, EInputDevice::Joypad };
    constexpr std::array FireActions{ EAction::Fire };
    constexpr std::array MoveActions{ EAction::Forward, EAction::Backward, EAction::Left, EAction::Right };
    const std::array<std::span<const EAction>, 2> BlockActions{ FireActions, MoveActions };
    constexpr std::string_view Separator = " : ";

    // Each line as its start and end, without the line break.
    std::vector<std::pair<size_t, size_t>> Lines;
    for (size_t Start = 0; Start <= Page.size();)
    {
        const size_t Break = std::min(Page.find('\n', Start), Page.size());
        const size_t End = Break > Start && Page[Break - 1] == '\r' ? Break - 1 : Break;
        Lines.emplace_back(Start, End);
        Start = Break + 1;
    }

    const auto Named = [&](const size_t Line) { return Page.substr(Lines[Line].first, Lines[Line].second - Lines[Line].first).find(Separator) != std::string::npos; };
    std::vector<size_t> Blocks;
    for (size_t Line = 0; Line + BlockLines <= Lines.size(); ++Line)
    {
        if (Named(Line) && Named(Line + 1) && Named(Line + 2) && (Line == 0 || !Named(Line - 1)) && (Line + BlockLines == Lines.size() || !Named(Line + BlockLines)))
        {
            Blocks.push_back(Line);
        }
    }

    if (Blocks.size() != BlockActions.size())
    {
        return Page;
    }

    // From the last line back, so the earlier lines' offsets hold.
    for (size_t Block = Blocks.size(); Block-- > 0;)
    {
        for (size_t Row = BlockLines; Row-- > 0;)
        {
            const FBindingTable& Table = Bindings.Table(Devices[Row]);
            const FBindingTable& Defaults = FKeyBindings::OriginalTable(Devices[Row]);
            std::string Keys;
            bool bChanged = false;
            for (const EAction Action : BlockActions[Block])
            {
                const FBinding& Binding = Table[size_t(Action)];
                bChanged |= Binding != Defaults[size_t(Action)];
                if ((Binding.Code & FixedBinding) == 0)
                {
                    Keys += (Keys.empty() ? "" : ", ") + BindingName(Binding);
                }
            }

            const size_t End = Lines[Blocks[Block] + Row].second;
            if (bChanged)
            {
                const size_t Value = Page.rfind(Separator, End) + Separator.size();
                Page.replace(Value, End - Value, Keys);
            }
        }
    }

    return Page;
}

// The screens' rows as the original showed them in cave\t1c2 with the first part of code 3 and the starting gatling, the help's first rows with the default keys,
// and v-inventory.gaf's short font record.
std::expected<std::string, std::string> VerifyInfoScreens(FResourceArchive& Archive)
{
    constexpr int32_t Top = 48;
    constexpr int32_t Rows = 9;
    const FCarriedKey Part{ .Id = 3, .bCode = true, .PartId = 1, .PartCount = 3, .CodeString = "ACTIVATE" };
    const FCarriedKey Key{ .Id = 2 };
    std::array<FInventoryWeapon, InfoWeaponSlots> Weapons;
    Weapons[0] = { .Name = "Gatling-II", .Count = 1000, .Max = 5000, .bBound = true };
    const FInfoLayout Inventory = LayoutInventory(std::array{ Part, Key }, Weapons, 0, Rows, Top);
    const auto RowText = [](const FInfoLayout& Layout, const size_t Row) { return Row < Layout.Rows.size() ? Layout.Rows[Row].Text : std::string(); };
    if (Inventory.Rows.size() != 3 || RowText(Inventory, 0) != "Code #3 : ACTIVATE-\?\?\?-\?\?\?" || RowText(Inventory, 1) != "Key #2" ||
        RowText(Inventory, 2) != "Gatling-II (1000/5000)" || Inventory.Rows[2].Y != Top + 5 * InfoRowHeight || !Inventory.bWalkedWeapons)
    {
        return std::unexpected(std::format("inventory rows {}: '{}', '{}', '{}'", Inventory.Rows.size(), RowText(Inventory, 0), RowText(Inventory, 1), RowText(Inventory, 2)));
    }

    const FInfoLayout Help = LayoutHelp(FKeyBindings::DefaultTable(EInputDevice::Keyboard), 0, Rows, Top);
    if (RowText(Help, 0) != "Help : key F1" || RowText(Help, 1) != "Panel Help : key F2" || RowText(Help, 2) != "Weapon #1 : key 1" || Help.Rows[2].Icon != EInfoIcon::Weapon)
    {
        return std::unexpected(std::format("help rows '{}', '{}', '{}'", RowText(Help, 0), RowText(Help, 1), RowText(Help, 2)));
    }

    constexpr size_t FontGlyphs = 256;
    const std::optional<std::vector<Font::FFont>> Fonts = LoadGafFonts(Archive, "common\\data\\menu\\v-inventory.gaf");
    if (!Fonts || Fonts->empty() || Fonts->front().Glyphs.size() != FontGlyphs)
    {
        return std::unexpected("v-inventory.gaf's font did not load");
    }

    return std::format("inventory and help rows as the original's, {} help rows with the default keys", Help.Count);
}

// The first level's page with the original's defaults stays as it is, a rebound key replaces only its own line's keys, and the port's modern defaults rename it.
bool VerifyBoundKeys()
{
    constexpr std::string_view Page = "Your mission : here.\r\n\r\n    Fire\t\tKeyboard : Space key\r\n\t\tMouse    : Left button\r\n\t\tJoyPad   : Button 1\r\n\r\n"
                                      "    Move\t\tKeyboard : Arrows\r\n\t\tMouse    : Right Button\r\n\t\tJoyPad   : as usual ...\r\n";
    FKeyBindings Bindings = FKeyBindings::Defaults();
    Bindings.Keyboard = FKeyBindings::OriginalTable(EInputDevice::Keyboard);
    const bool bDefaultsKept = NameBoundKeys(std::string(Page), Bindings) == Page;
    constexpr uint32_t LeftCtrl = 0x22;
    Bindings.Keyboard[size_t(EAction::Fire)] = { .Code = LeftCtrl };
    std::string Expected(Page);
    Expected.replace(Expected.find("Space key"), std::string_view("Space key").size(), CodeName(LeftCtrl));
    return bDefaultsKept && NameBoundKeys(std::string(Page), Bindings) == Expected && NameBoundKeys(std::string(Page), FKeyBindings::Defaults()) != Page;
}

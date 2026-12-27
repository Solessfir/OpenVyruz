#include "Game/Audio.h"
#include "Game/Collision.h"
#include "Game/Coop.h"
#include "Game/Engine.h"
#include "Game/Extras.h"
#include "Game/Input.h"
#include "Game/Language.h"
#include "Game/Level.h"
#include "Game/Menu.h"
#include "Game/MenuFlow.h"
#include "Game/Misc.h"
#include "Game/Score.h"
#include "Game/Session.h"
#include "Game/Settings.h"
#include "Game/Verify.h"
#include "Game/Loop.h"
#include "Game/Panel.h"
#include "Pg/File.h"
#include "Pg/Font.h"
#include "Pg/Gaf.h"
#include "Pg/ResourceArchive.h"
#include "Pg/Sound.h"
#include "Platform/Window.h"
#include "Render/Renderer.h"
#include "Tools/Compress.h"
#include "Tools/Extract.h"

#include <GLFW/glfw3.h>
#include <GamepadMappings.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <numbers>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
constexpr int64_t SpriteDepthLayerCount = 4;
constexpr int64_t SpriteDepthLayerMask = SpriteDepthLayerCount - 1;
constexpr int64_t BodyDepthLayer = 0;
constexpr int64_t ShadowDepthLayer = 1;
constexpr int64_t MiddleDepthLayer = 2;
constexpr int64_t InGroundDepthLayer = 3;
constexpr int64_t ZShadowDepthOffset = 64;
constexpr std::string_view TankKind = "tank";
constexpr std::string_view TurretKind = "turret";
constexpr std::string_view GeneratorKind = "staticgen";

// ObjectDraw at 00431ae0 draws a walker's body (kind 0x19) 32 pixels above its other sprites.
float BodyLift(const FLevelObject& Object, const bool bShadow)
{
    constexpr float WalkerLift = 32.f;
    return !bShadow && Object.SubType == "walker" ? WalkerLift : 0.f;
}
constexpr uint32_t FirstOccludingMapLayer = 2;

// ObjectDraw at 00431d60 truncates world + 0.5 before applying scroll and altitude.
constexpr int64_t SpriteCoordinate(const float World)
{
    return int64_t(double(World) + 0.5);
}
static_assert(SpriteCoordinate(2.49f) == 2);
static_assert(SpriteCoordinate(2.5f) == 3);
static_assert(SpriteCoordinate(-2.5f) == -2);

// ObjectDraw at 00431ae0 gives In-ground precedence over the Z-shadow depth bias.
constexpr int64_t SpriteDepth(const int64_t GroundY, const bool bShadow, const bool bInGround, const bool bZShadow)
{
    const bool bShiftDepth = !bShadow && !bInGround && bZShadow;
    const int64_t DepthY = bShiftDepth ? std::max(int64_t{ 0 }, GroundY - ZShadowDepthOffset) : GroundY;
    const int64_t Layer = bShadow || bShiftDepth ? ShadowDepthLayer : bInGround ? InGroundDepthLayer : BodyDepthLayer;
    return DepthY * SpriteDepthLayerCount + Layer;
}
static_assert(SpriteDepth(100, false, false, false) == 400);
static_assert(SpriteDepth(100, true, true, true) == 401);
static_assert(SpriteDepth(100, false, true, true) == 403);
static_assert(SpriteDepth(100, false, false, true) == 145);
static_assert(SpriteDepth(32, false, false, true) == 1);

// LevelCompositeSprites at 00420070 flushes all layer-3 ground decals before shadows and bodies.
constexpr bool SpriteDrawsBefore(const int64_t LeftDepth, const int64_t RightDepth)
{
    const bool bLeftGround = (LeftDepth & SpriteDepthLayerMask) == InGroundDepthLayer;
    const bool bRightGround = (RightDepth & SpriteDepthLayerMask) == InGroundDepthLayer;
    return bLeftGround != bRightGround ? bLeftGround : LeftDepth < RightDepth;
}
static_assert(SpriteDrawsBefore(SpriteDepth(2915, false, true, true), SpriteDepth(2903, true, false, false)));
static_assert(!SpriteDrawsBefore(SpriteDepth(2903, true, false, false), SpriteDepth(2915, false, true, true)));
static_assert(SpriteDrawsBefore(SpriteDepth(2903, false, false, false), SpriteDepth(2903, true, false, false)));

// The 1-based frame UpdateAnimation (0045e7e0) shows Age milliseconds after StartAnimation, without the frames' sounds; an animation that does not loop holds its last frame.
uint32_t AnimationFrameAt(const Gaf::FAnimation& Animation, const uint32_t Age)
{
    constexpr uint32_t LoopFlag = 2;
    const uint32_t Count = uint32_t(Animation.Frames.size());
    const bool bLoop = (Animation.Flags & LoopFlag) != 0;
    const uint32_t LoopStart = Animation.LoopStart >= 1 && Animation.LoopStart <= Count ? Animation.LoopStart : 1;
    int64_t Left = Age;
    uint32_t Frame = 1;
    // A pass over every frame without any time spent stops on the frame reached.
    for (uint32_t Steps = 0; Count != 0 && Steps <= Count; ++Steps)
    {
        const int64_t Duration = int64_t(Animation.Frames[Frame - 1].Duration) * AnimationPeriodMilliseconds;
        if (Left < Duration)
        {
            return Frame;
        }

        Left -= Duration;
        Steps = Duration > 0 ? 0 : Steps;
        if (++Frame > Count)
        {
            if (!bLoop)
            {
                return Count;
            }

            Frame = LoopStart;
        }
    }

    return Count == 0 ? 0 : Frame;
}

// Sprites of runtime FX objects belong to no placed object.
constexpr size_t NoObjectIndex = SIZE_MAX;

struct FObjectSprite
{
    // Added to the bitmap as 0xRRGGBB.
    uint32_t Specular = 0;
    size_t SheetIndex = 0;
    size_t ObjectIndex = 0;
    bool bShadow = false;
    // A tank's turret top: the animation after its 24 body poses, one frame per top pose (ObjectDraw at 00431ae0, kind 0x20).
    bool bTop = false;
    // A Use-delta-packing lift or gate stores later frames as changes over the first, which ObjectDraw (00431ae0, FUN_00433710) draws underneath first.
    bool bDeltaBase = false;
    // A turret's fixed base: the animation after its 24 top poses, drawn under the top (ObjectDraw, kind 0x1e).
    bool bTurretBase = false;
    // A generator's working light, its Shadow-gaf's animation 1: played while it is closed for a birth and drawn above its body (ObjectDraw, kind 0x17).
    bool bGeneratorLight = false;
    Gaf::FAnimationFrame Frame;
    float X = 0.f;
    float Y = 0.f;
    int64_t Depth = 0;
    ESpriteBlend Blend = ESpriteBlend::Opaque;
    float Stretch = 1.f;
    uint32_t Diffuse = 0xffffff;
    // Below one, drawn blended by this alpha.
    float Alpha = 1.f;
    // Degrees clockwise about the sprite's position (DrawAnimationFrame's turn).
    float Rotation = 0.f;
};

struct FObjectSprites
{
    std::vector<FSpriteSheet> Sheets;
    std::vector<std::vector<Gaf::FAnimation>> Animations;
    std::vector<FObjectSprite> Sprites;
    std::unordered_map<std::string, size_t> SheetIndices;
};

// The port's co-op ring bands, Sacred's style, in the view's pixels: a flattened ring (half as tall as wide) between two radii, with a dark rim,
// a see-through dark track and a white fill, which the drawing tints. Each band comes as RingSteps + 1 frames, filled from none to all clockwise from the top,
// made RingScale times finer than the view so the scaled-up view keeps them smooth; premultiplied for SoftAlpha.
struct FRingBand
{
    float Inner = 0.f;
    float Outer = 0.f;
};
constexpr FRingBand EnergyRingBand{ .Inner = 27.f, .Outer = 29.5f };
constexpr FRingBand ShieldRingBand{ .Inner = 31.f, .Outer = 34.f };
constexpr uint32_t RingSteps = 32;
constexpr float RingScale = 3.f;
constexpr float RingFlatten = 0.5f;
constexpr float RingMargin = 2.f;
constexpr uint32_t RingFrameWidth = uint32_t(2.f * (ShieldRingBand.Outer + RingMargin) * RingScale);
constexpr uint32_t RingFrameHeight = uint32_t(2.f * (ShieldRingBand.Outer * RingFlatten + RingMargin) * RingScale);

std::vector<std::vector<uint32_t>> MakeRingFrames(const FRingBand Band)
{
    constexpr float RimWidth = 0.5f;
    constexpr float FillAlpha = 0.85f;
    constexpr float TrackAlpha = 0.2f;
    constexpr float RimAlpha = 0.35f;
    constexpr float FullTurn = 2.f * std::numbers::pi_v<float>;
    constexpr float ChannelMax = 255.f;
    // One texel of the frame, in the view's pixels: how wide every edge is smoothed.
    constexpr float Smooth = 1.f / RingScale;
    const auto Inside = [](const float Radius, const float Low, const float High)
    { return std::clamp((Radius - Low) / Smooth + 0.5f, 0.f, 1.f) * std::clamp((High - Radius) / Smooth + 0.5f, 0.f, 1.f); };
    std::vector<std::vector<uint32_t>> Frames;
    for (uint32_t Step = 0; Step <= RingSteps; ++Step)
    {
        const float Share = float(Step) / float(RingSteps);
        std::vector<uint32_t>& Pixels = Frames.emplace_back(size_t{ RingFrameWidth } * RingFrameHeight);
        for (uint32_t Y = 0; Y < RingFrameHeight; ++Y)
        {
            for (uint32_t X = 0; X < RingFrameWidth; ++X)
            {
                const float Across = (float(X) + 0.5f - float(RingFrameWidth) * 0.5f) / RingScale;
                const float Down = (float(Y) + 0.5f - float(RingFrameHeight) * 0.5f) / RingScale / RingFlatten;
                const float Radius = std::hypot(Across, Down);
                const float Whole = Inside(Radius, Band.Inner, Band.Outer);
                const float Track = Inside(Radius, Band.Inner + RimWidth, Band.Outer - RimWidth);
                // How far round from the top, clockwise on the screen, and how much of the texel lies before the fill's end.
                const float Turn = std::fmod(std::atan2(Across, -Down) / FullTurn + 1.f, 1.f);
                const float Filled = Share <= 0.f ? 0.f : std::clamp((Share - Turn) * FullTurn * Radius / Smooth + 0.5f, 0.f, 1.f);
                const float Fill = Track * Filled * FillAlpha;
                const float Alpha = Fill + Track * (1.f - Filled) * TrackAlpha + (Whole - Track) * RimAlpha;
                const uint32_t White = uint32_t(std::lround(Fill * ChannelMax));
                Pixels[size_t{ Y } * RingFrameWidth + X] = White | White << 8 | White << 16 | uint32_t(std::lround(std::clamp(Alpha, 0.f, 1.f) * ChannelMax)) << 24;
            }
        }
    }

    return Frames;
}

// Loads a GAF's sheet once and returns its index.
std::optional<size_t> FindOrLoadSheet(FObjectSprites& Sprites, FResourceArchive& Archive, FRenderer& Renderer, const std::string& Path)
{
    auto [Sheet, bInserted] = Sprites.SheetIndices.try_emplace(Path, Sprites.Sheets.size());
    if (bInserted)
    {
        std::optional<FObjectGaf> Gaf = LoadObjectGaf(Archive, Path);
        if (!Gaf)
        {
            Sprites.SheetIndices.erase(Sheet);
            return std::nullopt;
        }

        Sprites.Sheets.push_back(Renderer.CreateSpriteSheet(Gaf->Bitmaps));
        Sprites.Animations.push_back(std::move(Gaf->Animations));
    }

    return Sheet->second;
}

// An actor's part of ObjectDraw (00431ae0): the walk it plays and the frames it last chose. Animation indices are 0-based into the GAF.
struct FActorAnimation
{
    // A walker's 24 or a spider's 4 walking animations, which only the object passes advance.
    std::vector<FAnimationPlayback> Walks;
    // Object +0x238: the pose a walker last walked in.
    int PreviousPose = 0;
    bool bInView = false;
    size_t BodyAnimation = 0;
    // 1-based; zero draws nothing.
    uint32_t BodyFrame = 0;
    size_t ShadowAnimation = 0;
    uint32_t ShadowFrame = 0;
};

// Animation indices AnimInitializeGraphics (00417b30) starts at fixed positions rather than from the class's GAF-index.
constexpr size_t CopRotAnimation = 24;
constexpr size_t SpiderRotAnimation = 4;
// A spider walks only at every sixth of its 24 poses: the four diagonals.
constexpr int SpiderPosesPerWalk = 6;

const std::vector<Gaf::FAnimation>* FindAnimations(const FObjectSprites& Sprites, const std::string& Path)
{
    const auto Sheet = Sprites.SheetIndices.find(Path);
    return Sheet == Sprites.SheetIndices.end() ? nullptr : &Sprites.Animations[Sheet->second];
}

std::optional<FActorAnimation> CreateActorAnimation(const FObjectBody& Body, const FLevel& Level, const FObjectSprites& Sprites)
{
    const FLevelObject& Object = Level.Objects[Body.ObjectIndex];
    const std::vector<Gaf::FAnimation>* const Animations = FindAnimations(Sprites, Object.GafPath);
    if (!Body.Actor || !Animations || Object.GafIndex < 1)
    {
        return std::nullopt;
    }

    FActorAnimation Actor{ .PreviousPose = Body.State.Pose };
    const size_t WalkCount = Object.SubType == "walker" ? size_t(ObjectDirectionCount) : Object.SubType == "spider" ? size_t(FourWayDirectionCount) : 0;
    for (size_t Walk = 0; Walk < WalkCount && size_t(Object.GafIndex - 1) + Walk < Animations->size(); ++Walk)
    {
        Actor.Walks.push_back(StartAnimation((*Animations)[size_t(Object.GafIndex - 1) + Walk]));
    }

    return Actor;
}

std::vector<std::optional<FActorAnimation>> CreateActorAnimations(const std::span<const FObjectBody> Bodies, const FLevel& Level, const FObjectSprites& Sprites)
{
    std::vector<std::optional<FActorAnimation>> Result(Level.Objects.size());
    for (const FObjectBody& Body : Bodies)
    {
        Result[Body.ObjectIndex] = CreateActorAnimation(Body, Level, Sprites);
    }

    return Result;
}

// The looping animation a placed object other than an actor, a door or a turret plays: Water-Wave FX, items, things.
// Graphic-update-needed classes (the FX, thing, ammo and decor libraries) advance in EngineUpdateObjects (004406e0) every step wherever they are; the others in ObjectDraw (00431ae0) while in the view's cells, in the update pass and again in the draw pass.
struct FPlacedAnimation
{
    size_t ObjectIndex = 0;
    size_t SheetIndex = 0;
    size_t Animation = 0;
    bool bGraphicUpdate = false;
    // A generator's light, which an open generator hides and rewinds to its first frame.
    bool bGeneratorLight = false;
    bool bHidden = false;
    FAnimationPlayback Playback;
};

std::optional<FPlacedAnimation> PlacedAnimationFor(const FObjectSprite& Sprite, const FObjectSprites& Sprites, const FLevel& Level,
    const std::span<const std::optional<FActorAnimation>> Actors)
{
    constexpr uint32_t LoopFlag = 2;
    const FLevelObject& Object = Level.Objects[Sprite.ObjectIndex];
    // A generator's light plays from its first animation whatever its length; its body holds its first frame.
    if (Sprite.bGeneratorLight)
    {
        const Gaf::FAnimation& Light = Sprites.Animations[Sprite.SheetIndex].front();
        return FPlacedAnimation{ .ObjectIndex = Sprite.ObjectIndex, .SheetIndex = Sprite.SheetIndex, .bGeneratorLight = true, .Playback = StartAnimation(Light) };
    }

    if (Sprite.bShadow || Sprite.bTop || Sprite.bTurretBase || Sprite.bDeltaBase || Actors[Sprite.ObjectIndex] || Object.SubType == "lift" || Object.SubType == "gate" ||
        Object.SubType == TurretKind || Object.SubType == "vyruz" || Object.SubType == GeneratorKind)
    {
        return std::nullopt;
    }

    const size_t Index = ObjectAnimationIndex(Object, false);
    const Gaf::FAnimation& Animation = Sprites.Animations[Sprite.SheetIndex][Index];
    if (Animation.Frames.size() <= 1 || (Animation.Flags & LoopFlag) == 0)
    {
        return std::nullopt;
    }

    return FPlacedAnimation{
        .ObjectIndex = Sprite.ObjectIndex,
        .SheetIndex = Sprite.SheetIndex,
        .Animation = Index,
        .bGraphicUpdate = ParseLevelFloat(Object.Properties.Find("Graphic-update-needed")).value_or(0.f) != 0.f,
        .Playback = StartAnimation(Animation),
    };
}

std::vector<FPlacedAnimation> CreatePlacedAnimations(const FObjectSprites& Sprites, const FLevel& Level, const std::span<const std::optional<FActorAnimation>> Actors)
{
    std::vector<FPlacedAnimation> Result;
    for (const FObjectSprite& Sprite : Sprites.Sprites)
    {
        if (std::optional<FPlacedAnimation> Placed = PlacedAnimationFor(Sprite, Sprites, Level, Actors))
        {
            Result.push_back(std::move(*Placed));
        }
    }

    return Result;
}

// ObjectDraw for a generator (kind 0x17): while it stands open (passable, object +0x5c bit 1) its light is hidden and set back to its first frame.
void SyncGeneratorLights(std::vector<FPlacedAnimation>& Animations, const FObjectSprites& Sprites, const std::span<const FObjectBody> Bodies)
{
    for (FPlacedAnimation& Placed : Animations)
    {
        const auto Body = Placed.bGeneratorLight ? std::ranges::find(Bodies, Placed.ObjectIndex, &FObjectBody::ObjectIndex) : Bodies.end();
        if (Body == Bodies.end())
        {
            continue;
        }

        Placed.bHidden = Body->bPassable;
        if (Placed.bHidden)
        {
            Placed.Playback = StartAnimation(Sprites.Animations[Placed.SheetIndex].front());
        }
    }
}

void StepPlacedAnimations(std::vector<FPlacedAnimation>& Animations, const FObjectSprites& Sprites, const FLevel& Level, const FViewCells View, const int32_t StepMilliseconds,
    const bool bDrawPass)
{
    for (FPlacedAnimation& Placed : Animations)
    {
        const FLevelObject& Object = Level.Objects[Placed.ObjectIndex];
        const bool bSteps = Placed.bGraphicUpdate ? !bDrawPass : View.Contains({ .X = Object.X, .Y = Object.Y });
        if (bSteps && !Object.bRemoved && !Placed.bHidden)
        {
            const FSoundEmitter Emitter = MakeSoundEmitter(Object.Properties.Find("Sample-channel-range"), Object.Properties.Find("Sample-channel-priority"), Object.X, Object.Y,
                Object.Altitude);
            UpdateAnimation(Placed.Playback, Sprites.Animations[Placed.SheetIndex][Placed.Animation], StepMilliseconds, &Emitter);
        }
    }
}

// The actor kinds of ObjectDraw (00431ae0), which runs for every object in the view's cells once per step in the update pass and again in the frame's draw pass; both advance walks by the step.
// Cops, jeeps, tanks and helis show their pose as a frame of a fixed animation; jeep and tank animations have a single looping frame, so playing them changes nothing.
void AnimateActors(std::vector<std::optional<FActorAnimation>>& Actors, const std::span<FObjectBody> Bodies, const FLevel& Level, const FObjectSprites& Sprites,
    const FViewCells View, const int32_t StepMilliseconds)
{
    for (std::optional<FActorAnimation>& Actor : Actors)
    {
        if (Actor.has_value())
        {
            Actor.value().bInView = false;
        }
    }

    for (FObjectBody& Body : Bodies)
    {
        std::optional<FActorAnimation>& Actor = Actors[Body.ObjectIndex];
        const FLevelObject& Object = Level.Objects[Body.ObjectIndex];
        const std::vector<Gaf::FAnimation>* const Animations = FindAnimations(Sprites, Object.GafPath);
        if (!Actor || !Body.Actor || !Animations || Object.bRemoved || Body.State.Pose < 1 || !View.Contains(Body.State.Position))
        {
            continue;
        }

        const int Pose = Body.State.Pose;
        const size_t Base = size_t(Object.GafIndex - 1);
        const bool bForward = Body.Actor->Command.Thrust == EPlayerThrust::Forward;
        Actor->bInView = true;
        Actor->ShadowAnimation = size_t(std::max(Object.ShadowIndex - 1, 0));
        Actor->ShadowFrame = uint32_t(Pose);
        Actor->BodyFrame = uint32_t(Pose);
        // ObjectDraw draws a burner (kind 0x1a) like a cop: its lean animations exist only for the player, so it always shows the rot animation.
        if (Object.SubType == "cop" || Object.SubType == "burner")
        {
            Actor->BodyAnimation = CopRotAnimation;
        }
        else if (Object.SubType == "thing")
        {
            // A moving thing keeps its one animation (ObjectDraw's thing case picks one per direction, and the Particle-of-Death has a single one).
            Actor->BodyAnimation = Base;
            Actor->BodyFrame = 1;
        }
        else if (Object.SubType == "jeep" || Object.SubType == "roller" || Object.SubType == TankKind)
        {
            Actor->BodyAnimation = (Object.SubType == TankKind ? 0 : Base) + size_t(Pose - 1);
            Actor->BodyFrame = 1;
        }
        else if (Object.SubType == "heli")
        {
            Actor->BodyAnimation = Base + size_t(SelectHeliTilt(*Body.Actor, Body.State.SpeedMagnitude));
        }
        else if (Object.SubType == "walker" && size_t(Pose) <= Actor->Walks.size())
        {
            // A new pose carries the walk on from the frame the previous pose's walk had reached.
            const bool bTurned = Pose != Actor->PreviousPose;
            FAnimationPlayback& Walk = Actor->Walks[size_t(Pose - 1)];
            const Gaf::FAnimation& Animation = (*Animations)[Base + size_t(Pose - 1)];
            if (bTurned)
            {
                const bool bHadWalk = Actor->PreviousPose >= 1 && size_t(Actor->PreviousPose) <= Actor->Walks.size();
                const FAnimationPlayback Previous = bHadWalk ? Actor->Walks[size_t(Actor->PreviousPose - 1)] : Walk;
                ShowFrame(Walk, Animation, Previous.bEnded ? 0 : Previous.Frame);
                Actor->PreviousPose = Pose;
            }

            if (bForward || bTurned)
            {
                UpdateAnimation(Walk, Animation, StepMilliseconds);
            }

            Actor->BodyAnimation = Base + size_t(Pose - 1);
            Actor->BodyFrame = Walk.bEnded ? 0 : Walk.Frame;
            Actor->ShadowFrame = 1;
        }
        else if (Object.SubType == "spider" && size_t((Pose - 1) / SpiderPosesPerWalk) < Actor->Walks.size())
        {
            // Between diagonals, or standing on one, a spider shows its turning pose and its walk restarts.
            const size_t Diagonal = size_t((Pose - 1) / SpiderPosesPerWalk);
            FAnimationPlayback& Walk = Actor->Walks[Diagonal];
            const Gaf::FAnimation& Animation = (*Animations)[Base + Diagonal];
            Actor->ShadowAnimation += Diagonal;
            Actor->ShadowFrame = 1;
            if ((Pose - 1) % SpiderPosesPerWalk == 0 && bForward)
            {
                UpdateAnimation(Walk, Animation, StepMilliseconds);
                Actor->BodyAnimation = Base + Diagonal;
                Actor->BodyFrame = Walk.bEnded ? 0 : Walk.Frame;
            }
            else
            {
                ShowFrame(Walk, Animation, 1);
                Actor->BodyAnimation = SpiderRotAnimation;
            }
        }
    }
}

// EngineVisitViewObjects at 00433b30 visits from one column left of the view and two rows above it, to three columns and five rows past its size (13 by 20 at 640x480), clamped to the grid.
FViewCells ViewCellsAround(const int CameraX, const int CameraY, const int ViewWidth, const FLevel& Level)
{
    constexpr int ExtraColumns = 3;
    constexpr int ExtraRows = 5;
    constexpr int LeadingColumns = 1;
    constexpr int LeadingRows = 2;
    const int Left = std::max(CameraX / int(BlockWidth) - LeadingColumns, 0);
    const int Top = std::max(CameraY / int(BlockHeight) - LeadingRows, 0);
    return {
        .Left = Left,
        .Top = Top,
        .Right = std::min(Left + ViewWidth / int(BlockWidth) + ExtraColumns, int(Level.GridWidth)),
        .Bottom = std::min(Top + int(ScreenHeight) / int(BlockHeight) + ExtraRows, int(Level.GridHeight)),
    };
}

// EngineVisitViewObjects (00433b30) steps the map animations in the view's cells in its update pass, each once the clock has passed its start time, playing their sounds from the cell on any channel at priority 0x3f (AnimStampSoundChannels from ObjectInitialize).
// Low details (Video Details) leave them out.
void StepDecorAnimations(std::vector<FDecorAnimation>& DecorAnimations, const FObjectSprites& Sprites, const FViewCells View, const uint32_t Clock, const int32_t StepMilliseconds)
{
    constexpr uint32_t DecorSoundPriority = 0x3f;
    for (FDecorAnimation& Decor : DecorAnimations)
    {
        const auto Sheet = Sprites.SheetIndices.find(Decor.GafPath);
        if (Decor.StartMilliseconds >= Clock || Sheet == Sprites.SheetIndices.end() || !View.Contains({ .X = Decor.X, .Y = Decor.Y }))
        {
            continue;
        }

        const FSoundEmitter Emitter{ .X = Decor.X, .Y = Decor.Y, .ChannelMask = Sound::FMixer::AllChannels, .Priority = DecorSoundPriority };
        UpdateAnimation(Decor.Playback, Sprites.Animations[Sheet->second][Decor.Animation], StepMilliseconds, &Emitter);
    }
}

// The draw pass of EngineVisitViewObjects draws each map animation's frame at its cell in the middle sprite layer, its depth biased by its terrain type.
void AddDecorSprites(std::vector<FObjectSprite>& Out, const std::span<const FDecorAnimation> DecorAnimations, const FObjectSprites& Sprites, const FViewCells View)
{
    for (const FDecorAnimation& Decor : DecorAnimations)
    {
        const auto Sheet = Sprites.SheetIndices.find(Decor.GafPath);
        if (Sheet == Sprites.SheetIndices.end() || !View.Contains({ .X = Decor.X, .Y = Decor.Y }))
        {
            continue;
        }

        const Gaf::FAnimation& Animation = Sprites.Animations[Sheet->second][Decor.Animation];
        if (Decor.Playback.bEnded || Decor.Playback.Frame == 0 || Decor.Playback.Frame > Animation.Frames.size())
        {
            continue;
        }

        const Gaf::FAnimationFrame& Frame = Animation.Frames[Decor.Playback.Frame - 1];
        Out.push_back({
            .SheetIndex = Sheet->second,
            .ObjectIndex = NoObjectIndex,
            .Frame = Frame,
            .X = Decor.X,
            .Y = Decor.Y,
            .Depth = (int64_t(Decor.Y) + Decor.DepthBias) * SpriteDepthLayerCount + MiddleDepthLayer,
            .Blend = FrameBlend(Frame),
        });
    }
}

struct FMapBox
{
    // Where the map lies in the view.
    float Left = 0.f;
    float Top = 0.f;
    float Width = 0.f;
    float Height = 0.f;
    // The part of the level it shows, in world pixels.
    float WorldLeft = 0.f;
    float WorldTop = 0.f;
    float WorldWidth = 0.f;
    float WorldHeight = 0.f;
};

// The port's map shows the cells that hold blocks, in the level's shape, as large as fits the view inside a margin and centred, where the original stretches the whole grid over the screen.
FMapBox LevelMapBox(const FLevel& Level, const float ViewWidth)
{
    const size_t CellCount = size_t(Level.GridWidth) * Level.GridHeight;
    uint32_t Left = Level.GridWidth;
    uint32_t Top = Level.GridHeight;
    uint32_t Right = 0;
    uint32_t Bottom = 0;
    for (size_t Cell = 0; Cell < CellCount; ++Cell)
    {
        for (uint32_t Layer = 0; Layer < Level.LayerCount; ++Layer)
        {
            const size_t Index = size_t(Layer) * CellCount + Cell;
            if (Index < Level.Map.size() && Level.Map[Index] != 0 && Level.Map[Index] <= Level.Blocks.size())
            {
                const uint32_t X = uint32_t(Cell % Level.GridWidth);
                const uint32_t Y = uint32_t(Cell / Level.GridWidth);
                Left = std::min(Left, X);
                Top = std::min(Top, Y);
                Right = std::max(Right, X + 1);
                Bottom = std::max(Bottom, Y + 1);
                break;
            }
        }
    }

    if (Right <= Left || Bottom <= Top)
    {
        return {};
    }

    constexpr float Margin = 40.f;
    FMapBox Box{
        .WorldLeft = float(Left * BlockWidth),
        .WorldTop = float(Top * BlockHeight),
        .WorldWidth = float((Right - Left) * BlockWidth),
        .WorldHeight = float((Bottom - Top) * BlockHeight),
    };
    const float Scale = std::min((ViewWidth - 2.f * Margin) / Box.WorldWidth, (ScreenHeight - 2.f * Margin) / Box.WorldHeight);
    Box.Width = std::floor(Box.WorldWidth * Scale);
    Box.Height = std::floor(Box.WorldHeight * Scale);
    Box.Left = std::floor((ViewWidth - Box.Width) / 2.f);
    Box.Top = std::floor((ScreenHeight - Box.Height) / 2.f);
    return Box;
}

// The map's picture (MapToggle at 00436460 with GobRenderMap at 0046b120): every MAP_ layer from the first, each block stretched into its cell's share of a screen-sized bitmap, which starts black; pixels left at 0x800 are transparent.
// The port's starts transparent instead, so the map lies over the blurred game. ponytail: point-samples the level instead of stretching block by block, so cell edges may round a pixel differently.
Gaf::FFrame RenderLevelMap(const FLevel& Level, const FMapBox& Box)
{
    constexpr uint16_t MapColorKey = 0x800;
    const uint32_t Width = uint32_t(Box.Width);
    const uint32_t Height = uint32_t(Box.Height);
    Gaf::FFrame Map{ .Width = Width, .Height = Height, .ColorKey = MapColorKey, .Pixels = std::vector<uint16_t>(size_t(Width) * Height, MapColorKey) };
    const uint64_t MapLeft = uint64_t(Box.WorldLeft);
    const uint64_t MapTop = uint64_t(Box.WorldTop);
    const uint64_t MapWidth = uint64_t(Box.WorldWidth);
    const uint64_t MapHeight = uint64_t(Box.WorldHeight);
    if (MapWidth == 0 || MapHeight == 0 || Width == 0 || Height == 0)
    {
        return Map;
    }

    for (uint32_t Y = 0; Y < Height; ++Y)
    {
        const uint64_t WorldY = MapTop + Y * MapHeight / Height;
        for (uint32_t X = 0; X < Width; ++X)
        {
            const uint64_t WorldX = MapLeft + X * MapWidth / Width;
            const size_t Cell = size_t(WorldY / BlockHeight) * Level.GridWidth + size_t(WorldX / BlockWidth);
            for (uint32_t Layer = 0; Layer < Level.LayerCount; ++Layer)
            {
                const uint32_t Block = Level.Map[size_t(Layer) * Level.GridWidth * Level.GridHeight + Cell];
                if (Block == 0 || Block > Level.Blocks.size())
                {
                    continue;
                }

                const Gaf::FFrame& Bitmap = Level.Blocks[Block - 1];
                const int64_t PixelX = int64_t(WorldX % BlockWidth) - Bitmap.TrimX;
                const int64_t PixelY = int64_t(WorldY % BlockHeight) - Bitmap.TrimY;
                if (PixelX < 0 || PixelY < 0 || PixelX >= int64_t(Bitmap.Width) || PixelY >= int64_t(Bitmap.Height))
                {
                    continue;
                }

                const uint16_t Pixel = Bitmap.Pixels[size_t(PixelY) * Bitmap.Width + size_t(PixelX)];
                if (Pixel != Bitmap.ColorKey)
                {
                    Map.Pixels[size_t(Y) * Width + X] = Pixel;
                }
            }
        }
    }

    return Map;
}

// ColorCombine at 0044f310 scales each diffuse channel by the other colour's through ColorModulate (0044e040), rounding down like it.
constexpr uint32_t ModulateColor(const uint32_t Color, const uint32_t By)
{
    constexpr uint32_t ChannelMask = 0xff;
    constexpr uint32_t ChannelBits = 8;
    uint32_t Result = 0;
    for (const uint32_t Shift : { 0u, ChannelBits, 2 * ChannelBits })
    {
        const uint32_t Channel = (Color >> Shift) & ChannelMask;
        const uint32_t Removed = ChannelMask - ((By >> Shift) & ChannelMask);
        Result |= (Channel - (((Removed + 1) * Channel) >> ChannelBits)) << Shift;
    }

    return Result;
}
static_assert(ModulateColor(0xd5d5d5, 0xffffff) == 0xd5d5d5);
static_assert(ModulateColor(0xffffff, 0x808080) == 0x808080);

struct FSpriteScale
{
    float X = 1.f;
    float Y = 1.f;
};

// DrawAnimationFrame at 0045eab0: frame event flags 0x40 (X), 0x80 (Y) or 0x100 (both) scale the stretch by the event value in percent.
FSpriteScale FrameScale(const Gaf::FAnimationFrame& Frame, const float Stretch)
{
    constexpr uint32_t ScaleXFlags = 0x140;
    constexpr uint32_t ScaleYFlags = 0x180;
    constexpr float PercentToRatio = 0.01f;
    const auto Scale = [&](const uint32_t Flags)
    {
        return (Frame.EventFlags & Flags) != 0 ? float(double(Frame.EventValue) * Stretch * PercentToRatio) : Stretch;
    };
    return { .X = Scale(ScaleXFlags), .Y = Scale(ScaleYFlags) };
}

// shortcut: initial poses only, use the behaviour update for animation state changes and attachments.
// The sprites of one object, appended unsorted.
std::expected<void, std::string> AddObjectSprites(FObjectSprites& Result, FResourceArchive& Archive, FRenderer& Renderer, const FLevel& Level, const size_t ObjectIndex)
{
    {
        const FLevelObject& Object = Level.Objects[ObjectIndex];
        for (const bool bShadow : { true, false })
        {
            const std::string& Path = bShadow ? Object.ShadowGafPath : Object.GafPath;
            const int BaseIndex = bShadow ? Object.ShadowIndex : Object.GafIndex;
            if (Path.empty() || BaseIndex == 0)
            {
                continue;
            }

            const std::optional<size_t> SheetIndex = FindOrLoadSheet(Result, Archive, Renderer, Path);
            if (!SheetIndex)
            {
                return std::unexpected("Cannot decode object GAF " + Path);
            }

            const auto& GafAnimations = Result.Animations[*SheetIndex];
            const size_t Index = ObjectAnimationIndex(Object, bShadow);
            if (size_t(BaseIndex - 1) + ObjectPoseCount(Object, bShadow) > GafAnimations.size())
            {
                if (GafAnimations.empty() && Result.Sheets[*SheetIndex].Frames.empty())
                {
                    continue;
                }

                return std::unexpected("Invalid animation index for " + Object.ClassName + " in " + Path);
            }

            for (int Pose = 0; Pose < ObjectPoseCount(Object, bShadow); ++Pose)
            {
                for (const Gaf::FAnimationFrame& Frame : GafAnimations[size_t(BaseIndex - 1 + Pose)].Frames)
                {
                    if (Frame.BitmapIndex != 0 && !IsSupportedDrawMode(Frame.DrawFlags))
                    {
                        return std::unexpected("Unsupported sprite blend for " + Object.ClassName + " in " + Path);
                    }
                }
            }

            const Gaf::FAnimation& Animation = GafAnimations[Index];
            if (Animation.Frames.empty() || Animation.Frames.front().BitmapIndex == 0)
            {
                continue;
            }

            const uint32_t DrawMode = Animation.Frames.front().DrawFlags & AnimationBlendMask;
            if (!IsSupportedDrawMode(Animation.Frames.front().DrawFlags))
            {
                return std::unexpected("Unsupported sprite blend for " + Object.ClassName + " in " + Path);
            }

            const int64_t GroundY = SpriteCoordinate(Object.Y);
            Result.Sprites.push_back({
                .SheetIndex = *SheetIndex,
                .ObjectIndex = ObjectIndex,
                .bShadow = bShadow,
                .Frame = Animation.Frames.front(),
                .X = float(SpriteCoordinate(Object.X)),
                .Y = float(GroundY) - (bShadow ? 0.f : Object.Altitude) - BodyLift(Object, bShadow),
                .Depth = SpriteDepth(GroundY, bShadow, Object.bInGround, Object.bZShadow),
                .Blend = DrawMode == AdditiveDrawMode ? ESpriteBlend::Additive : DrawMode == InverseSourceDrawMode ? ESpriteBlend::InverseSourceColor : ESpriteBlend::Opaque,
            });

            // A generator's Shadow-gaf also holds its light as animation 1, beside the shadow its Shadow-index names.
            if (bShadow && Object.SubType == GeneratorKind && !GafAnimations.front().Frames.empty())
            {
                FObjectSprite Light = Result.Sprites.back();
                Light.bShadow = false;
                Light.bGeneratorLight = true;
                Light.Frame = GafAnimations.front().Frames.front();
                Result.Sprites.push_back(Light);
            }

            const bool bDoor = Object.SubType == "lift" || Object.SubType == "gate";
            if (!bShadow && bDoor && ParseLevelFloat(Object.Properties.Find("Use-delta-packing")).value_or(0.f) != 0.f)
            {
                FObjectSprite Base = Result.Sprites.back();
                Base.bDeltaBase = true;
                Result.Sprites.insert(Result.Sprites.end() - 1, Base);
            }

            // The top shares the body's depth key and is drawn after it.
            const size_t TopIndex = size_t(Object.GafIndex - 1 + ObjectDirectionCount);
            if (!bShadow && Object.SubType == TankKind && TopIndex < GafAnimations.size() && GafAnimations[TopIndex].Frames.size() == ObjectDirectionCount)
            {
                FObjectSprite Top = Result.Sprites.back();
                Top.bTop = true;
                Top.Frame = GafAnimations[TopIndex].Frames[Index - size_t(Object.GafIndex - 1)];
                Result.Sprites.push_back(Top);
            }

            if (!bShadow && Object.SubType == TurretKind && TopIndex < GafAnimations.size() && !GafAnimations[TopIndex].Frames.empty())
            {
                FObjectSprite Base = Result.Sprites.back();
                Base.bTurretBase = true;
                Base.Frame = GafAnimations[TopIndex].Frames.front();
                Result.Sprites.insert(Result.Sprites.end() - 1, Base);
            }
        }
    }

    return {};
}

std::expected<FObjectSprites, std::string> CreateObjectSprites(FResourceArchive& Archive, FRenderer& Renderer, const FLevel& Level)
{
    // Collect unique object GAF paths, read their raw bytes sequentially, then decode and pack their sprite sheets in parallel across CPU cores.
    std::vector<std::string> UniquePaths;
    std::unordered_map<std::string, size_t> Seen;
    for (const FLevelObject& Object : Level.Objects)
    {
        for (const bool bShadow : { true, false })
        {
            const std::string& Path = bShadow ? Object.ShadowGafPath : Object.GafPath;
            const int BaseIndex = bShadow ? Object.ShadowIndex : Object.GafIndex;
            if (!Path.empty() && BaseIndex != 0 && Seen.try_emplace(Path, UniquePaths.size()).second)
            {
                UniquePaths.push_back(Path);
            }
        }
    }

    std::vector<std::optional<std::vector<uint8_t>>> RawFiles(UniquePaths.size());
    for (size_t Index = 0; Index < UniquePaths.size(); ++Index)
    {
        RawFiles[Index] = Archive.Read(UniquePaths[Index]);
    }

    struct FDecodedSheet
    {
        bool bOk = false;
        FPackedSheet Packed;
        std::vector<Gaf::FAnimation> Animations;
    };
    std::vector<FDecodedSheet> Decoded(UniquePaths.size());
    std::atomic<size_t> NextIndex{ 0 };
    const auto Worker = [&]
    {
        for (;;)
        {
            const size_t Index = NextIndex.fetch_add(1, std::memory_order_relaxed);
            if (Index >= UniquePaths.size())
            {
                break;
            }

            if (!RawFiles[Index])
            {
                continue;
            }

            if (std::optional<FObjectGaf> Gaf = DecodeObjectGaf(*RawFiles[Index]))
            {
                Decoded[Index].Packed = FRenderer::PackSpriteSheet(Gaf->Bitmaps);
                Decoded[Index].Animations = std::move(Gaf->Animations);
                Decoded[Index].bOk = true;
            }
        }
    };

    const size_t ThreadCount = std::min(UniquePaths.size(), std::max<size_t>(1, std::thread::hardware_concurrency()));
    if (ThreadCount > 1)
    {
        std::vector<std::jthread> Threads;
        Threads.reserve(ThreadCount - 1);
        for (size_t Index = 1; Index < ThreadCount; ++Index)
        {
            Threads.emplace_back(Worker);
        }

        Worker();
    }
    else
    {
        Worker();
    }

    FObjectSprites Result;
    Result.Sheets.reserve(UniquePaths.size());
    Result.Animations.reserve(UniquePaths.size());
    for (size_t Index = 0; Index < UniquePaths.size(); ++Index)
    {
        if (!Decoded[Index].bOk)
        {
            return std::unexpected("Cannot decode object GAF " + UniquePaths[Index]);
        }

        Result.SheetIndices.emplace(UniquePaths[Index], Result.Sheets.size());
        Result.Sheets.push_back(Renderer.UploadSpriteSheet(Decoded[Index].Packed));
        Result.Animations.push_back(std::move(Decoded[Index].Animations));
    }

    for (size_t ObjectIndex = 0; ObjectIndex < Level.Objects.size(); ++ObjectIndex)
    {
        if (std::expected<void, std::string> Added = AddObjectSprites(Result, Archive, Renderer, Level, ObjectIndex); !Added)
        {
            return std::unexpected(Added.error());
        }
    }

    std::stable_sort(Result.Sprites.begin(), Result.Sprites.end(), [](const FObjectSprite& A, const FObjectSprite& B) { return SpriteDrawsBefore(A.Depth, B.Depth); });
    return Result;
}

void UpdateObjectSprites(FObjectSprites& Sprites, const FLevel& Level, const std::vector<std::optional<FActorAnimation>>& Actors, const std::span<const FDoor> Doors,
    const std::span<const FPlacedAnimation> PlacedAnimations)
{
    std::vector<const FDoor*> DoorOf(Level.Objects.size(), nullptr);
    for (const FDoor& Door : Doors)
    {
        DoorOf[Door.ObjectIndex] = &Door;
    }

    std::vector<const FPlacedAnimation*> PlacedOf(Level.Objects.size(), nullptr);
    for (const FPlacedAnimation& Placed : PlacedAnimations)
    {
        PlacedOf[Placed.ObjectIndex] = &Placed;
    }

    for (FObjectSprite& Sprite : Sprites.Sprites)
    {
        // The light stands where the body does, 90 rows deeper (depth + 0x168), and shows only while its generator is closed.
        if (Sprite.bGeneratorLight)
        {
            const FLevelObject& Object = Level.Objects[Sprite.ObjectIndex];
            const FPlacedAnimation* const Light = PlacedOf[Sprite.ObjectIndex];
            const std::vector<Gaf::FAnimationFrame>& Frames = Sprites.Animations[Sprite.SheetIndex].front().Frames;
            const uint32_t Frame = !Light || Light->bHidden || Light->Playback.bEnded ? 0 : Light->Playback.Frame;
            Sprite.Frame = Frame >= 1 && Frame <= Frames.size() ? Frames[Frame - 1] : Gaf::FAnimationFrame{};
            Sprite.Blend = FrameBlend(Sprite.Frame);
            constexpr int64_t LightDepthBias = 0x168;
            const int64_t GroundY = SpriteCoordinate(Object.Y);
            Sprite.X = float(SpriteCoordinate(Object.X));
            Sprite.Y = float(GroundY) - Object.Altitude - BodyLift(Object, false);
            Sprite.Depth = SpriteDepth(GroundY, false, Object.bInGround, Object.bZShadow) + LightDepthBias;
            continue;
        }

        const FLevelObject& Object = Level.Objects[Sprite.ObjectIndex];
        const std::vector<Gaf::FAnimation>& Animations = Sprites.Animations[Sprite.SheetIndex];
        const Gaf::FAnimation& Animation = Animations[ObjectAnimationIndex(Object, Sprite.bShadow)];
        Sprite.Frame = Animation.Frames.empty() ? Gaf::FAnimationFrame{} : Animation.Frames.front();
        // An actor is drawn only from the view's cells, with the frames its last object pass chose.
        if (const std::optional<FActorAnimation>& Actor = Actors[Sprite.ObjectIndex]; Actor && !Sprite.bTop)
        {
            const size_t Index = Sprite.bShadow ? Actor->ShadowAnimation : Actor->BodyAnimation;
            const uint32_t Frame = Sprite.bShadow ? Actor->ShadowFrame : Actor->BodyFrame;
            const bool bShown = Actor->bInView && Index < Animations.size() && Frame >= 1 && Frame <= Animations[Index].Frames.size();
            Sprite.Frame = bShown ? Animations[Index].Frames[Frame - 1] : Gaf::FAnimationFrame{};
        }

        if (const FPlacedAnimation* const Placed = PlacedOf[Sprite.ObjectIndex]; Placed && !Sprite.bShadow)
        {
            const std::vector<Gaf::FAnimationFrame>& Frames = Animations[Placed->Animation].Frames;
            const uint32_t Frame = Placed->Playback.bEnded ? 0 : Placed->Playback.Frame;
            Sprite.Frame = Frame >= 1 && Frame <= Frames.size() ? Frames[Frame - 1] : Gaf::FAnimationFrame{};
        }

        // A gate or lift shows the animation its state machine plays.
        if (const FDoor* const Door = DoorOf[Sprite.ObjectIndex]; Door && !Sprite.bShadow)
        {
            const size_t Index = size_t(Object.GafIndex - 1) + Door->Animation;
            const uint32_t Frame = Sprite.bDeltaBase ? 1 : Door->Playback.bEnded ? 0 : Door->Playback.Frame;
            const bool bShown = Index < Animations.size() && Frame >= 1 && Frame <= Animations[Index].Frames.size();
            Sprite.Frame = bShown ? Animations[Index].Frames[Frame - 1] : Gaf::FAnimationFrame{};
        }

        if (Sprite.bTop)
        {
            const int Direction = Object.Direction < ObjectDirectionCount ? Object.Direction : 0;
            const size_t Frame = Object.TopPose > 0 ? size_t(Object.TopPose - 1) : size_t(Direction);
            Sprite.Frame = Sprites.Animations[Sprite.SheetIndex][size_t(Object.GafIndex - 1 + ObjectDirectionCount)].Frames[Frame];
        }

        if (Sprite.bTurretBase)
        {
            Sprite.Frame = Sprites.Animations[Sprite.SheetIndex][size_t(Object.GafIndex - 1 + ObjectDirectionCount)].Frames.front();
        }
        // A wreck has lost its upper half: a tank's top or a turret's gun.
        else if (Object.bWrecked && !Sprite.bShadow && (Sprite.bTop || Object.SubType == TurretKind))
        {
            Sprite.Frame = {};
        }

        const uint32_t DrawMode = Sprite.Frame.DrawFlags & AnimationBlendMask;
        Sprite.Blend = DrawMode == AdditiveDrawMode ? ESpriteBlend::Additive : DrawMode == InverseSourceDrawMode ? ESpriteBlend::InverseSourceColor : ESpriteBlend::Opaque;
        const int64_t GroundY = SpriteCoordinate(Object.Y);
        Sprite.X = float(SpriteCoordinate(Object.X));
        Sprite.Y = float(GroundY) - (Sprite.bShadow ? 0.f : Object.Altitude) - BodyLift(Object, Sprite.bShadow);
        Sprite.Depth = SpriteDepth(GroundY, Sprite.bShadow, Object.bInGround, Object.bZShadow);
    }

    std::stable_sort(Sprites.Sprites.begin(), Sprites.Sprites.end(), [](const FObjectSprite& A, const FObjectSprite& B) { return SpriteDrawsBefore(A.Depth, B.Depth); });
}

// A level object by its index, which stays valid while the object list grows.
struct FObjectHandle
{
    std::vector<FLevelObject>* Objects = nullptr;
    std::optional<size_t> Index;

    FLevelObject* operator->() const { return &(*Objects)[*Index]; }
    FLevelObject& operator*() const { return (*Objects)[*Index]; }
    explicit operator bool() const { return Index.has_value(); }
};

// One player of a level: its object, movement class, ship and inventory, and what its steps carry from one to the next.
struct FLevelPlayer
{
    FObjectHandle Object;
    size_t Index = 0;
    // The name a player other than the local one goes by; the local one's is the settings' session name.
    std::string Name;
    // The network's: the player's slot, and whether its ship moves by what the network says, with the fire it last sent.
    uint8_t Slot = HostSlot;
    bool bRemote = false;
    bool bNetFire = false;
    // A co-op client's: the host says this player died.
    bool bNetDead = false;
    std::optional<FMovementClass> Class;
    std::optional<FPlayerState> State;
    FPlayerInventory Inventory;
    // The smaller side of the player's current frame, which AnimUpdateBounds makes the body's bounds.
    float SpriteSize = 0.f;
    std::optional<uint32_t> HitClock;
    // Object +0xcc of the dead player: EngineUpdateObjects ends the game when it runs out.
    std::optional<int32_t> DeathTimer;
    FDeathDrift DeathDrift;
    // The port's co-op: a player out of energy is down for this long, unable to steer or fire and left alone by the enemies, unless a teammate stays close long enough to bring it back.
    std::optional<int32_t> DownTimer;
    int32_t ReviveTime = 0;
    uint32_t DownFxTimer = 0;
    bool bLocalHelping = false;
    // The times the player came back where the team last saved: the host's count moves a client's ship there, and the client's own comes back with its ship.
    uint32_t Respawns = 0;
    // The forward input of the last step, which a blocked motor answers with start-engine.wav, and the fire input, which the voices follow.
    bool bThrustInput = false;
    bool bFireInput = false;
    // The host's count of what the player collected, which a client hears its own pickups by.
    uint32_t Collected = 0;
    // The voice lines of a player other than the local one, which the host sends on to that player's machine.
    std::vector<FVoiceLine> Voices;
    // What a player other than the local one is told, which the host sends on to that player's machine.
    FMessages Messages;
};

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

// The cash --infiniteMoney keeps the player at.
constexpr float CheatMoney = 999999.f;

// A cheat's switch for a command-line argument in any case, or null for any other argument.
bool FCheats::* CheatFlag(const std::string_view Argument)
{
    static constexpr std::pair<std::string_view, bool FCheats::*> Flags[] = {
        { "--godmode", &FCheats::bGodMode },
        { "--infiniteammo", &FCheats::bInfiniteAmmo },
        { "--allweapons", &FCheats::bAllWeapons },
        { "--allweapon", &FCheats::bAllWeapons },
        { "--infinitemoney", &FCheats::bInfiniteMoney },
        { "--coopdummy", &FCheats::bCoopDummy },
    };
    std::string Lower(Argument);
    std::ranges::transform(Lower, Lower.begin(), [](const char Character) { return char(std::tolower(uint8_t(Character))); });
    const auto Found = std::ranges::find(Flags, std::string_view(Lower), &std::pair<std::string_view, bool FCheats::*>::first);
    return Found == std::end(Flags) ? nullptr : Found->second;
}

// The campaign in LEVEL-ID order (tower.floor), which the lifts follow. CAVE\T3C2 has no LEVEL-ID; T3C1's lift leads to it, so it is 3.5.
// CAVE\T2C3 (2.5) is the one level no lift leads to.
constexpr std::array<std::pair<std::string_view, std::string_view>, 24> CampaignLevels = { {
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

// A co-op client waits for the host to announce a level, with the window kept alive; none once the host is gone or the window closes.
std::optional<std::string> WaitForCoopLevel(GLFWwindow* const Window, FRenderer& Renderer, FCoopLink& Coop)
{
    std::printf("Co-op: waiting for the host's level\n");
    while (!glfwWindowShouldClose(Window) && !bWorldEndedUnderMenu)
    {
        PollEvents(Window);
        Coop.Poll();
        if (Coop.IsLost())
        {
            return std::nullopt;
        }

        if (std::optional<std::string> Level = Coop.TakeLevel())
        {
            return Level;
        }

        if (Renderer.BeginFrame())
        {
            Renderer.EndFrame();
        }

        glfwWaitEventsTimeout(0.01);
    }

    return std::nullopt;
}

// One level of LoopLevels: runs until the window closes, the player takes a lift (the next level's path, with the player in Carried), or a menu ends or restarts the level.
// A level loaded from a session takes its objects and the player's numbers from Restore; any other becomes the default session, in Session and on disk.
std::expected<FLevelEnd, std::string> RunLevel(GLFWwindow* const Window, FRenderer& Renderer, FResourceArchive& Archive, const std::string& LevelPath,
    const std::optional<std::pair<float, float>> Start, const FCheats& Cheats, std::optional<FCarriedPlayer>& Carried, const std::span<const std::string> DebugLevels,
    FPanel* const Panel, const FMenuArt* const MenuArt, std::optional<FSession>& Session, const FSession* const Restore, FSettings& Settings,
    const std::vector<FDemoRecord>* const Demo, const bool bShowPage, FCoopLink* const Coop)
{
    // A co-op client's level is the host's: it shows what the host sends and decides nothing of its own.
    const bool bPuppet = Coop && !Coop->IsHost();
    // SessionLoad (0042ba00) loads the session's .3do in place of the level's, which also sets the difficulty.
    // A co-op client takes the host's session objects in memory without writing untrusted data to disk.
    const std::optional<std::string> SessionObjects = bPuppet && Restore && Coop && Coop->GetLevelSession()
        ? std::optional<std::string>(Coop->GetLevelSession()->Objects)
        : Restore ? ReadSessionObjects(*Restore) : std::nullopt;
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
    // The level's players, the local one first; a deque keeps each where it is as others join, so the names below stay bound to the local one.
    std::deque<FLevelPlayer> Players(1);
    FLevelPlayer& Local = Players.front();
    Local.Object = { .Objects = &Level->Objects, .Index = PlayerFound };
    const FObjectHandle& PlayerObject = Local.Object;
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
    std::jthread PackBlocksThread([&] { PackedBlocks = FRenderer::PackSpriteSheet(Level->Blocks); });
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
    // The port's wide view, which every view-bound pass follows; a demo keeps the original's, so its recorded steps meet the same objects.
    const auto LevelViewWidth = [&] { return Demo ? ScreenWidth : WideViewWidth(Window); };
    float GameViewWidth = LevelViewWidth();
    std::optional<FMovementClass>& PlayerClass = Local.Class;
    std::optional<FPlayerState>& Player = Local.State;
    std::optional<FTerrainCollision> Terrain;
    const uint32_t FramePeriod = DisplayFramePeriod();
    std::optional<FCombat> Combat;
    // Session +0x101c: the last step, which the draw pass plays again.
    uint32_t LastStepMilliseconds = 0;
    std::vector<FObjectBody> Bodies = CreateObjectBodies(*Level);
    // The co-op toughening the hunters have now (CoopHunterScale).
    float HunterScale = 1.f;
    // The level's own objects, which every machine has under the same index; later ones a client maps from the host's.
    const size_t PlacedObjects = Level->Objects.size();
    // A further player's ship: a level object of the player's class, whose sprites the steps' created objects bring.
    const auto AddPlayer = [&](const uint8_t Slot, std::string Name, const float X, const float Y) -> FLevelPlayer*
    {
        const std::optional<size_t> Created = PlayerObject && Combat ? CreateLevelObject(*Level, PlayerObject->ClassName, X, Y) : std::nullopt;
        if (!Created)
        {
            return nullptr;
        }

        FLevelPlayer& Added = Players.emplace_back();
        Added.Object = { .Objects = &Level->Objects, .Index = *Created };
        Added.Index = *Created;
        Added.Slot = Slot;
        Added.Name = std::move(Name);
        Added.Messages.Forward();
        if (std::expected<FMovementClass, std::string> AddedClass = ReadMovementClass(*Added.Object))
        {
            Added.Class = *AddedClass;
            Added.State = SpawnPlayer(*Added.Object, *Added.Class);
            Added.Inventory = CreateInventory(*Added.Object);
            ApplyDifficulty(Settings.Difficulty(), *Combat, {}, Added.Inventory, true);
            Added.Inventory.Arms = Combat->StartArms;
        }

        Combat->CreatedObjects.push_back(*Created);
        return &Added;
    };
    // The players in the level, those who left not counted.
    const auto ActivePlayers = [&] { return size_t(std::ranges::count_if(Players, [](const FLevelPlayer& Each) { return Each.State.has_value(); })); };
    // The hunters toughen for every player beyond the first.
    const auto RescaleHunters = [&]
    {
        if (const float Wanted = CoopHunterScale(ActivePlayers()); Wanted != HunterScale)
        {
            ScaleHunters(Bodies, Wanted / HunterScale);
            HunterScale = Wanted;
        }
    };
    Local.Index = PlayerObject.Index.value_or(Level->Objects.size());
    const size_t PlayerIndex = Local.Index;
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
    // The port's explosion light, bright in the middle and gone at its edge, and its low-shield glow, which rises toward the view's corners.
    const FSpriteSheet LightSheet = Renderer.CreateGradientSheet([](const float Distance) { return std::max(0.f, 1.f - Distance) * std::max(0.f, 1.f - Distance); });
    // The co-op rings' bands, made at the first co-op frame.
    std::optional<FSpriteSheet> RingSheet;
    const FSpriteSheet EdgeSheet = Renderer.CreateGradientSheet(
        [](const float Distance)
        {
            constexpr float GlowStart = 0.75f;
            constexpr float GlowFull = 1.4f;
            const float Rise = std::clamp((Distance - GlowStart) / (GlowFull - GlowStart), 0.f, 1.f);
            return Rise * Rise;
        });
    const auto GreyLevel = [](const float Level) { return uint32_t(std::clamp(Level, 0.f, 1.f) * 255.f) * 0x010101u; };
    FMessages Messages;
    constexpr std::array<uint16_t, 4> RadarColors = { 0x7c00, 0x03e0, 0x7fe0, 0x001f };
    std::vector<Gaf::FFrame> RadarPixels;
    for (const uint16_t Color : RadarColors)
    {
        RadarPixels.push_back({ .Width = 1, .Height = 1, .ColorKey = uint16_t(~Color & 0x7fff), .Pixels = { Color } });
    }

    const FSpriteSheet ColorSheet = Renderer.CreateSpriteSheet(RadarPixels);
    UploadBatch.reset();
    FPlayerInventory& Inventory = Local.Inventory;
    Inventory = Carried ? Carried->Inventory : PlayerObject ? CreateInventory(*PlayerObject) : FPlayerInventory{};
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
                ApplyDifficulty(Settings.Difficulty(), *Combat, Bodies, Inventory, true);
                // A carried inventory's arms are the last level's; every level arms the player afresh.
                Inventory.Arms = Combat->StartArms;
                const FPlayerTarget Target{ .State = *Player, .Radius = PlayerClass->Radius, .Inventory = Inventory, .ObjectIndex = PlayerIndex };
                ActivateGenerators(*Level, Bodies, FPlayerTargets(&Target, 1));
                // The carried player object brings its weapons, loaded first and in the same order, and the game clock runs on.
                if (Carried)
                {
                    Combat->Clock = Carried->Clock;
                    if (Carried->Weapon.Weapon < Combat->Weapons.size() && Carried->WeaponSlots.size() == Inventory.Arms.SlotStates.size())
                    {
                        Inventory.Arms.Weapon = Carried->Weapon;
                        Inventory.Arms.Slot = Carried->WeaponSlot;
                        Inventory.Arms.SlotStates = Carried->WeaponSlots;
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
                    if (Restore->WeaponSlot >= 1 && Restore->WeaponSlot <= Inventory.Arms.SlotStates.size())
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

                // --coopDummy puts a second ship of the player's class beside the first; the steps' created objects give it its sprites.
                constexpr float DummyGap = 64.f;
                if (Cheats.bCoopDummy && !Demo && !Coop)
                {
                    AddPlayer(Net::MaxPeers + 1, "Dummy", PlayerObject->X + DummyGap, PlayerObject->Y);
                }

                // Every other member of a network game arrives beside the local player; the host adds the later ones as they join.
                if (Coop)
                {
                    Local.Slot = Coop->GetLocalSlot();
                    // Each client starts its ship along the row from the host's, in its slot's place, as the host places the others.
                    if (Local.Slot != HostSlot && Player)
                    {
                        Player->Position.X += DummyGap * float(Local.Slot);
                        Player->PreviousPosition = Player->Position;
                        Player->Center = CollisionFromWorld(Player->Position);
                        PlayerObject->X = Player->Position.X;
                    }

                    Coop->TakeJoined();
                    Coop->TakeLeft();
                    const float StartX = PlayerObject->X - DummyGap * float(Local.Slot);
                    for (const FCoopMember& Member : Coop->GetMembers())
                    {
                        if (Member.Slot != Local.Slot)
                        {
                            if (FLevelPlayer* const Added = AddPlayer(Member.Slot, Member.Name, StartX + DummyGap * float(Member.Slot), PlayerObject->Y))
                            {
                                Added->bRemote = true;
                            }
                        }
                    }

                    // Teammates who came through the lift keep their inventories as the local player does, with this level's class values and, if they fit, their weapons.
                    for (const auto& [Slot, Kept] : Carried ? Carried->Team : decltype(Carried->Team){})
                    {
                        const auto Mate = std::ranges::find(Players, Slot, &FLevelPlayer::Slot);
                        if (Mate == Players.end() || &*Mate == &Local)
                        {
                            continue;
                        }

                        FPlayerInventory Class = std::exchange(Mate->Inventory, Kept);
                        Mate->Inventory.Absorptions = std::move(Class.Absorptions);
                        Mate->Inventory.Weight = Class.Weight;
                        Mate->Inventory.ShieldUpStep = Class.ShieldUpStep;
                        ApplyDifficulty(Settings.Difficulty(), *Combat, {}, Mate->Inventory, true);
                        const FPlayerArms& KeptArms = Kept.Arms;
                        Mate->Inventory.Arms = std::move(Class.Arms);
                        if (KeptArms.Weapon.Weapon < Combat->Weapons.size() && KeptArms.SlotStates.size() == Mate->Inventory.Arms.SlotStates.size())
                        {
                            Mate->Inventory.Arms.Weapon = KeptArms.Weapon;
                            Mate->Inventory.Arms.Slot = KeptArms.Slot;
                            Mate->Inventory.Arms.SlotStates = KeptArms.SlotStates;
                        }
                    }
                }

                RescaleHunters();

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
            .WeaponSlot = Inventory.Arms.Slot,
            .DifficultyLevel = Settings.DifficultyLevel,
            .ShotsHit = Inventory.ShotsHit,
            .ShotsMissed = Inventory.ShotsMissed,
            .Kills = Inventory.Kills,
            .Earned = int(Inventory.Earned),
            .Money = int(Inventory.Money),
        };
        // A session holds the local player only; the other players' ships stay out of its objects.
        std::vector<std::pair<FLevelObject*, bool>> Others;
        for (FLevelPlayer& Each : Players)
        {
            if (&Each != &Local && Each.Object)
            {
                Others.emplace_back(&*Each.Object, std::exchange(Each.Object->bRemoved, true));
            }
        }

        const FSessionPlayer Writer{
            .ObjectIndex = Player ? PlayerIndex : SIZE_MAX,
            .X = Player ? Player->Position.X : 0.f,
            .Y = Player ? Player->Position.Y : 0.f,
            .Direction = Player ? Player->Direction : 0,
            .Inventory = &Inventory,
            .State = Player ? &*Player : nullptr,
            .TurnTimeout = PlayerClass ? PlayerClass->TurnTimeout : 0,
        };
        // A session keeps the hunters as a lone player meets them, since loading it toughens them again for the players then.
        std::vector<FObjectBody> Unscaled;
        if (HunterScale != 1.f)
        {
            Unscaled = Bodies;
            ScaleHunters(Unscaled, 1.f / HunterScale);
        }

        std::pair<FSession, std::string> Current(Written, FormatSessionObjects(*Level, Unscaled.empty() ? Bodies : Unscaled, *Doors, Writer, Settings.DifficultyLevel));
        for (const auto& [Object, bRemoved] : Others)
        {
            Object->bRemoved = bRemoved;
        }

        return Current;
    };
    const auto WriteCurrentSession = [&](const bool bDefault, const std::pair<FSession, std::string>& Current, const std::span<const uint16_t> Thumbnail)
    {
        if (!WriteSession(Settings.Folder, bDefault, Current.first, Current.second, Thumbnail))
        {
            std::fprintf(stderr, "Cannot write a session in %s\n", Settings.Folder.string().c_str());
        }
    };

    // EngineRunLevel writes the default session as the level starts, unless the level came from a session; a co-op client's level is the host's.
    if (!Restore && !Demo && !bPuppet)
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
            .X = float((int32_t(GameViewWidth) >> 1) + TextX),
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
            const FMapBox Box = LevelMapBox(*Level, GameViewWidth);
            MapSheet = Renderer.CreateSpriteSheet({ RenderLevelMap(*Level, Box) });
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

        for (const FLevelPlayer& Each : Players)
        {
            if (Each.Object && Each.State)
            {
                Each.Object->X = Each.State->Position.X;
                Each.Object->Y = Each.State->Position.Y;
                Each.Object->Direction = (Each.State->Pose - 1) / (PlayerPoseCount / ObjectDirectionCount);
            }
        }
    };
    const auto CarriedNow = [&]
    {
        FCarriedPlayer Now{
            .Object = *PlayerObject,
            .State = *Player,
            .Inventory = Inventory,
            .Weapon = Inventory.Arms.Weapon,
            .WeaponSlot = Inventory.Arms.Slot,
            .WeaponSlots = Inventory.Arms.SlotStates,
            .Clock = Combat ? Combat->Clock : 1,
        };
        for (const FLevelPlayer& Each : Players)
        {
            if (&Each != &Local && Each.State && !Each.DownTimer && !Each.DeathTimer)
            {
                Now.Team.emplace_back(Each.Slot, Each.Inventory);
            }
        }

        return Now;
    };
    std::optional<FMenuSheets> MenuSheets;
    // EngineReadActionKeys (0043b5c0) and InputActionPressed (0041d4c0) read the actions through the device's bindings (InputActionDown at 0041d650).
    const auto ActionDown = [&](const EAction Action) { return IsActionDown(Window, Settings.Controls(), Action) || IsGamepadActionDown(Action); };
    bool bEscapeDown = ActionDown(EAction::Menu);
    // Where the voice lines of a player's pickups, surprises, kills and hits go: none for the host's or a lone game's own player, whose lines are said here, else the player's list, which the host sends on.
    // A client says its own player's lines as the host sends them, so its own run of the same events says nothing.
    const auto VoicesOf = [&](FLevelPlayer& Each) { return &Each == &Local && !bPuppet ? nullptr : &Each.Voices; };
    // The port's co-op: the lift, by index, that has said it waits for the others; it says so again only after everyone has left it.
    std::optional<size_t> LiftWait;
    // Whether a player stands fully inside a lift's box, as ObjectUpdateLevelExit asks of the rider.
    const auto LiftHolds = [&](const FDoor& Lift, const FLevelPlayer& Each)
    {
        const auto Body = std::ranges::find(Bodies, Lift.ObjectIndex, &FObjectBody::ObjectIndex);
        if (Body == Bodies.end() || !Each.State || !Each.Class)
        {
            return false;
        }

        const float Spare = Body->Class.Radius - Each.Class->Radius;
        return std::abs(Each.State->Center.X - Body->State.Center.X) <= Spare && std::abs(Each.State->Center.Y - Body->State.Center.Y) <= Spare;
    };
    // Where a co-op player who stayed down comes back: the level's start, then the place the team last saved.
    FCollisionPoint TeamRespawn = PlayerObject ? FCollisionPoint{ .X = PlayerObject->X, .Y = PlayerObject->Y } : FCollisionPoint{};
    // A co-op player's ship, once a teammate is out of energy, waits to be revived rather than exploding.
    const auto IsCoop = [&] { return ActivePlayers() > 1; };
    // The port's co-op messages about one player, centred as the original's key and code messages are: that player reads its own words and every other player the others'.
    const auto SayToPlayers = [&](const FLevelPlayer& Subject, const std::string& Own, const std::string& Others, const uint32_t Color)
    {
        constexpr int32_t CentreOffsetX = -180;
        constexpr int32_t CentreOffsetY = -100;
        constexpr uint32_t LifeMilliseconds = 3000;
        constexpr uint32_t Font = 6;
        for (FLevelPlayer& Viewer : Players)
        {
            FMessages& Shown = &Viewer == &Local ? Messages : Viewer.Messages;
            Shown.Add({
                .Text = &Viewer == &Subject ? Own : Others,
                .X = float((Shown.ViewWidth >> 1) + CentreOffsetX),
                .Y = float((int32_t(ScreenHeight) >> 1) + CentreOffsetY),
                .LifeMilliseconds = LifeMilliseconds,
                .Font = Font,
                .Color = { .Diffuse = Color },
            }, EMessagePlacement::Replace);
        }
    };
    const auto NameOf = [&](const FLevelPlayer& Each) { return &Each == &Local ? Settings.PlayerName : Each.Name; };
    double CameraX = PlayerObject ? PlayerObject->X - GameViewWidth * 0.5 : 0.0;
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
            .bLocked = Inventory.Arms.bLocked,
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
            Values.WeaponSlot = Inventory.Arms.Slot;
            // The weapon in hand's ammo stock (object +0x248); an empty slot holds none.
            if (Inventory.Arms.Slot >= 1 && Inventory.Arms.Slot <= Inventory.Arms.SlotStates.size() && Inventory.Arms.Weapon.Weapon < Combat->Weapons.size())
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
            .X = float((int32_t(GameViewWidth) >> 1) + NameX),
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
    bool& bThrustInput = Local.bThrustInput;
    bool& bFireInput = Local.bFireInput;
    // The surprise whose tune plays.
    ESurprise TuneSurprise = ESurprise::None;
    // The weapon switches already heard; the level's own first selection plays nothing.
    std::optional<uint32_t> HeardWeaponSwitches;
    // Session +0x2090: the shield alarm's repeat timer.
    int32_t ShieldAlarmTimer = 0;
    // The port's hit flash, from 0 to 1, which a hit on the player raises and time fades.
    float HitFlash = 0.f;
    // The port's shake from a big blast near the player, in pixels, which time fades; it moves only the drawn view.
    float BlastShake = 0.f;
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
        const int Width = int(GameViewWidth);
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
    constexpr int32_t DeathMilliseconds = 10000;
    std::optional<int32_t>& DeathTimer = Local.DeathTimer;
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
                ClearLastShots(Inventory);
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
        while (!glfwWindowShouldClose(Window) && !bWorldEndedUnderMenu)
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
    // ReadPlayerInput through InputActionPressed (0041d4c0), the live part: the keys, the mouse's sight and the port's pad. It runs once per step of a living player.
    // A ship as the network carries it, and the state a remote one takes from it.
    // The network's numbers are taken only as the game keeps them itself: finite, on the map, with directions and poses in range, so a bad packet reaches past no table.
    const auto Finite = [](const auto... Values) { return (std::isfinite(Values) && ...); };
    const auto OnMap = [&](const FCollisionPoint Point)
    {
        return FCollisionPoint{ .X = std::clamp(Point.X, 0.f, float(Level->WorldExtentX)), .Y = std::clamp(Point.Y, 0.f, float(Level->WorldExtentY)) };
    };
    const auto InDirections = [](const int32_t Direction) { return std::clamp(Direction, 0, ObjectDirectionCount - 1); };
    const auto MakeShip = [&](const FLevelPlayer& Each)
    {
        FCoopShip Ship{ .Slot = Each.Slot, .bFire = Each.bFireInput, .bThrust = Each.bThrustInput, .WeaponSlot = uint8_t(Each.Inventory.Arms.Slot), .Respawns = Each.Respawns };
        if (Each.State)
        {
            const FPlayerState& State = *Each.State;
            Ship.Position = State.Position;
            Ship.Velocity = State.Velocity;
            Ship.Speed = State.Speed;
            Ship.SpeedMagnitude = State.SpeedMagnitude;
            Ship.Direction = State.Direction;
            Ship.Pose = State.Pose;
            Ship.TargetPose = State.TargetPose;
            Ship.ReactorMilliseconds = State.ReactorMilliseconds;
            Ship.bInvisible = State.bInvisible;
        }

        return Ship;
    };
    // The network's positions come in steps, twenty a second from the host and some sixty from a client. Each networked object is drawn gliding from where it was drawn to the newest position over the time the one before took to come, a step behind but without the stairs.
    struct FGlide
    {
        FCollisionPoint From;
        FCollisionPoint To;
        uint32_t At = 0;
        uint32_t Span = 1;
    };
    std::unordered_map<size_t, FGlide> Glides;
    const auto GlideAt = [](const FGlide& Glide, const uint32_t Now)
    {
        const float Share = std::min(1.f, float(Now - Glide.At) / float(Glide.Span));
        return FCollisionPoint{ .X = Glide.From.X + (Glide.To.X - Glide.From.X) * Share, .Y = Glide.From.Y + (Glide.To.Y - Glide.From.Y) * Share };
    };
    const auto NoteGlide = [&](const size_t Index, const FCollisionPoint Position)
    {
        // A late update glides no slower than this, and a teleport, a respawn or a lift does not glide at all.
        constexpr uint32_t LongestSpan = 250;
        constexpr float JumpDistance = 160.f;
        const uint32_t Now = ClockMilliseconds();
        const auto [Found, bNew] = Glides.try_emplace(Index, FGlide{ .From = Position, .To = Position, .At = Now });
        if (bNew)
        {
            return;
        }

        FGlide& Glide = Found->second;
        const FCollisionPoint Drawn = GlideAt(Glide, Now);
        const bool bJump = std::hypot(Position.X - Drawn.X, Position.Y - Drawn.Y) > JumpDistance;
        Glide = { .From = bJump ? Position : Drawn, .To = Position, .At = Now, .Span = std::clamp(Now - Glide.At, 1u, LongestSpan) };
    };
    const auto ApplyShip = [&](FLevelPlayer& Each, const FCoopShip& Ship)
    {
        if (!Each.State || !Finite(Ship.Position.X, Ship.Position.Y, Ship.Velocity.X, Ship.Velocity.Y, Ship.Speed, Ship.SpeedMagnitude))
        {
            return;
        }

        const FCollisionPoint Position = OnMap(Ship.Position);
        NoteGlide(Each.Index, Position);

        FPlayerState& State = *Each.State;
        State.PreviousPosition = State.Position;
        State.Position = Position;
        State.Center = CollisionFromWorld(Position);
        State.Velocity = Ship.Velocity;
        State.Speed = Ship.Speed;
        State.SpeedMagnitude = Ship.SpeedMagnitude;
        State.Direction = InDirections(Ship.Direction);
        State.Pose = std::clamp(Ship.Pose, 1, PlayerPoseCount);
        State.TargetPose = std::clamp(Ship.TargetPose, 1, PlayerPoseCount);
        State.ReactorMilliseconds = Ship.ReactorMilliseconds;
        // The host runs every player's surprises, so its own copy says whether a ship is invisible.
        State.bInvisible = bPuppet ? Ship.bInvisible : State.bInvisible;
        Each.bNetFire = Ship.bFire;
        Each.bThrustInput = Ship.bThrust;
        if (Combat && Ship.WeaponSlot >= 1 && Ship.WeaponSlot <= Each.Inventory.Arms.SlotStates.size() && Ship.WeaponSlot != Each.Inventory.Arms.Slot)
        {
            FMessages Unheard;
            SelectPlayerWeapon(*Combat, Ship.WeaponSlot, Each.Inventory, Unheard);
        }
    };
    const auto PlayerInSlot = [&](const uint8_t Slot) -> FLevelPlayer*
    {
        const auto Found = std::ranges::find(Players, Slot, &FLevelPlayer::Slot);
        return Found != Players.end() && Found->State ? &*Found : nullptr;
    };
    const auto IsPlayerObject = [&](const size_t Index) { return std::ranges::contains(Players, Index, &FLevelPlayer::Index); };
    // The host: the objects it created since its last snapshot, the players' ships left out, and the world now.
    size_t SentObjects = Level->Objects.size();
    uint32_t SnapshotAt = 0;
    uint32_t ShipAt = 0;
    const auto SendWorld = [&]
    {
        std::vector<FCoopCreated> Created;
        for (size_t Index = SentObjects; Index < Level->Objects.size(); ++Index)
        {
            if (!IsPlayerObject(Index))
            {
                const FLevelObject& Object = Level->Objects[Index];
                Created.push_back({ .Object = uint32_t(Index), .ClassName = Object.ClassName, .Position = { .X = Object.X, .Y = Object.Y } });
            }
        }

        SentObjects = Level->Objects.size();
        Coop->SendCreated(Created);
        FCoopSnapshot Snapshot{ .Clock = Combat ? Combat->Clock : 0, .bPaused = bPaused, .Money = Local.Inventory.Money, .Earned = Local.Inventory.Earned };
        for (const FCarriedKey& Key : Local.Inventory.Keys)
        {
            Snapshot.Keys.push_back({ .Id = Key.Id, .bCode = Key.bCode, .PartId = Key.PartId, .PartCount = Key.PartCount, .CodeString = Key.CodeString });
        }

        for (const FLevelPlayer& Each : Players)
        {
            if (!Each.State)
            {
                continue;
            }

            FCoopPlayer& Sent = Snapshot.Players.emplace_back(FCoopPlayer{
                .Ship = MakeShip(Each),
                .Name = &Each == &Local ? Settings.PlayerName : Each.Name,
                .Energy = Each.Inventory.Energy,
                .EnergyMax = Each.Inventory.EnergyMax,
                .Shield = Each.Inventory.Shield,
                .ShieldMax = Each.Inventory.ShieldMax,
                .bDown = Each.DownTimer.has_value(),
                .bDead = Each.DeathTimer.has_value(),
                .Collected = Each.Collected,
                .Surprises = Each.Inventory.Surprises.Collected,
                .Surprise = Each.Inventory.Surprises.Carried.empty() ? uint8_t(0) : uint8_t(Each.Inventory.Surprises.Carried.front().Type),
            });
            for (const FAmmoStock& Stock : Each.Inventory.Ammo)
            {
                Sent.Ammo.push_back(Stock.Count);
            }
        }

        for (const FObjectBody& Body : Bodies)
        {
            if (Level->Objects[Body.ObjectIndex].bRemoved)
            {
                continue;
            }

            Snapshot.Bodies.push_back({
                .Object = uint32_t(Body.ObjectIndex),
                .Position = Body.State.Position,
                .Direction = Body.State.Direction,
                .Pose = Body.State.Pose,
                .TopPose = Body.Actor ? Body.Actor->TopPose : 0,
                .TurretDirection = Body.Turret ? Body.Turret->Direction : 0,
                .Energy = Body.Energy,
                .Shield = Body.Shield,
                .bInvisible = Body.bInvisible,
                .bPassable = Body.bPassable,
            });
        }

        const size_t Bytes = (Level->Objects.size() + 7) / 8;
        Snapshot.Removed.resize(Bytes);
        Snapshot.Wrecked.resize(Bytes);
        for (size_t Index = 0; Index < Level->Objects.size(); ++Index)
        {
            // A player's ship is its own machine's business, whose index the others give to another ship.
            if (IsPlayerObject(Index))
            {
                continue;
            }

            const uint8_t Bit = uint8_t(1u << (Index % 8));
            Snapshot.Removed[Index / 8] |= Level->Objects[Index].bRemoved ? Bit : 0;
            Snapshot.Wrecked[Index / 8] |= Level->Objects[Index].bWrecked ? Bit : 0;
        }

        for (const FPickup& Pickup : Pickups)
        {
            uint8_t Slots = 0;
            for (const size_t Taker : Pickup.Takers)
            {
                const auto Each = std::ranges::find(Players, Taker, &FLevelPlayer::Index);
                Slots |= Each != Players.end() ? uint8_t(1u << Each->Slot) : 0;
            }

            if (Slots != 0)
            {
                Snapshot.Takers.emplace_back(uint32_t(Pickup.ObjectIndex), Slots);
            }
        }

        Coop->SendSnapshot(Snapshot);
    };
    // A client: the host's later objects under this machine's own indices.
    std::unordered_map<size_t, size_t> HostObjects;
    const auto LocalObject = [&](const size_t HostIndex) -> std::optional<size_t>
    {
        if (HostIndex < PlacedObjects)
        {
            return HostIndex;
        }

        const auto Found = HostObjects.find(HostIndex);
        return Found != HostObjects.end() ? std::optional(Found->second) : std::nullopt;
    };
    const auto TakeCreated = [&](const std::vector<FCoopCreated>& Created)
    {
        for (const FCoopCreated& Object : Created)
        {
            if (Object.Object < PlacedObjects || HostObjects.contains(Object.Object) || !Finite(Object.Position.X, Object.Position.Y))
            {
                continue;
            }

            const FCollisionPoint Position = OnMap(Object.Position);
            if (const std::optional<size_t> Index = CreateLevelObject(*Level, Object.ClassName, Position.X, Position.Y))
            {
                HostObjects[Object.Object] = *Index;
                if (std::optional<FObjectBody> Body = CreateObjectBody(*Level, *Index))
                {
                    Bodies.push_back(std::move(*Body));
                }

                if (Combat)
                {
                    Combat->CreatedObjects.push_back(*Index);
                }
            }
        }
    };
    bool bFirstSnapshot = true;
    std::vector<FObjectBody*> SnapshotBodyOf;
    const auto TakeSnapshot = [&](const FCoopSnapshot& Snapshot)
    {
        if (Combat)
        {
            Combat->Clock = Snapshot.Clock;
        }

        bPaused = Snapshot.bPaused;

        if (Finite(Snapshot.Money, Snapshot.Earned))
        {
            Local.Inventory.Money = Snapshot.Money;
            Local.Inventory.Earned = Snapshot.Earned;
        }
        Local.Inventory.Keys.clear();
        for (const FCoopKey& Key : Snapshot.Keys)
        {
            Local.Inventory.Keys.push_back({ .Id = Key.Id, .bCode = Key.bCode, .PartId = Key.PartId, .PartCount = Key.PartCount, .CodeString = Key.CodeString });
        }

        for (const FCoopPlayer& Sent : Snapshot.Players)
        {
            if (Sent.Ship.Slot > Net::MaxPeers || !Finite(Sent.Ship.Position.X, Sent.Ship.Position.Y, Sent.Energy, Sent.EnergyMax, Sent.Shield, Sent.ShieldMax) ||
                !std::ranges::all_of(Sent.Ammo, [](const float Count) { return std::isfinite(Count); }))
            {
                continue;
            }

            const FCollisionPoint SentPosition = OnMap(Sent.Ship.Position);
            FLevelPlayer* Each = PlayerInSlot(Sent.Ship.Slot);
            if (!Each && Sent.Ship.Slot != Local.Slot && PlayerObject)
            {
                Each = AddPlayer(Sent.Ship.Slot, Sent.Name, SentPosition.X, SentPosition.Y);
                if (Each)
                {
                    Each->bRemote = true;
                    RescaleHunters();
                }
            }

            if (!Each || !Each->State)
            {
                continue;
            }

            if (Each != &Local)
            {
                ApplyShip(*Each, Sent.Ship);
            }
            else if (Sent.Collected > Local.Collected && GameAudio)
            {
                GameAudio->PlayPickup();
            }

            // The host brought this machine's ship back where the team last saved.
            if (Each == &Local && Sent.Ship.Respawns != Local.Respawns)
            {
                Local.State->Position = Local.State->PreviousPosition = SentPosition;
                Local.State->Center = CollisionFromWorld(SentPosition);
                Local.State->Velocity = {};
                Local.Respawns = Sent.Ship.Respawns;
            }

            Each->Collected = Sent.Collected;

            FPlayerInventory& Owned = Each->Inventory;
            // The host's copy of this ship collected a surprise, which this machine runs as well for the ship's handling and look, with its blinking icon; its text replaces the host's.
            if (Each == &Local && Sent.Surprises != Owned.Surprises.Collected && Combat)
            {
                if (Sent.Surprise > uint8_t(ESurprise::Random) && Sent.Surprise <= uint8_t(ESurprise::Nop))
                {
                    RouteVoices(VoicesOf(Local));
                    CollectSurprise(*Combat, Owned, ESurprise(Sent.Surprise), Messages);
                    RouteVoices(nullptr);
                }

                Owned.Surprises.Collected = Sent.Surprises;
            }

            Owned.bHit = Owned.bHit || Sent.Energy + Sent.Shield < Owned.Energy + Owned.Shield;
            Owned.Energy = std::max(0.f, Sent.Energy);
            Owned.EnergyMax = std::max(0.f, Sent.EnergyMax);
            Owned.Shield = std::max(0.f, Sent.Shield);
            Owned.ShieldMax = std::max(0.f, Sent.ShieldMax);
            for (size_t Stock = 0; Stock < std::min(Sent.Ammo.size(), Owned.Ammo.size()); ++Stock)
            {
                Owned.Ammo[Stock].Count = Sent.Ammo[Stock];
            }

            const bool bWasDown = Each->DownTimer.has_value();
            Each->DownTimer = Sent.bDown ? std::optional<int32_t>(1) : std::nullopt;
            Each->bNetDead = Sent.bDead;
            Each->State->bDying = Sent.bDown || Sent.bDead || Each->DeathTimer.has_value();
            if (Sent.bDown && !bWasDown)
            {
                if (Combat && Each->Object)
                {
                    SpawnDownBurst(*Combat, Each->State->Position, float(Each->Object->Altitude));
                }

                if (Each == &Local)
                {
                    if (GameAudio)
                    {
                        GameAudio->StopMotor();
                        GameAudio->PlayFinaleFlash();
                    }

                    constexpr uint32_t DownVoiceDelay = 250;
                    constexpr uint32_t DownVoiceDuration = 1500;
                    constexpr uint32_t DownVoiceHold = 3000;
                    QueueVoice(EVoice::Help, DownVoiceDelay, DownVoiceDuration, DownVoiceHold);
                }
            }
            else if (bWasDown && !Sent.bDown && !Sent.bDead)
            {
                if (GameAudio && (Each == &Local || Each->bLocalHelping))
                {
                    GameAudio->PlayReviveComplete();
                }

                Each->bLocalHelping = false;
            }
        }

        // Players the host no longer has have left.
        for (FLevelPlayer& Each : Players)
        {
            if (&Each != &Local && Each.State && !std::ranges::contains(Snapshot.Players, Each.Slot, [](const FCoopPlayer& Sent) { return Sent.Ship.Slot; }))
            {
                Each.State.reset();
                Each.DownTimer.reset();
                Each.DeathTimer.reset();
                Each.ReviveTime = 0;
                Each.DownFxTimer = 0;
                Each.bLocalHelping = false;
                Each.bNetDead = false;
                Each.Object->bRemoved = true;
                RescaleHunters();
            }
        }

        SnapshotBodyOf.assign(Level->Objects.size(), nullptr);
        for (FObjectBody& Body : Bodies)
        {
            SnapshotBodyOf[Body.ObjectIndex] = &Body;
        }

        for (const FCoopBody& Sent : Snapshot.Bodies)
        {
            const std::optional<size_t> Index = LocalObject(Sent.Object);
            FObjectBody* const Body = Index && *Index < SnapshotBodyOf.size() ? SnapshotBodyOf[*Index] : nullptr;
            if (!Body || !Finite(Sent.Position.X, Sent.Position.Y, Sent.Energy, Sent.Shield))
            {
                continue;
            }

            // An actor has its poses per direction for each direction; no other body goes past the player's 48.
            const FCollisionPoint Position = OnMap(Sent.Position);
            const int32_t Poses = Body->Actor ? ObjectDirectionCount * Body->Actor->PosesPerDirection : PlayerPoseCount;
            NoteGlide(Body->ObjectIndex, Position);
            Body->State.PreviousPosition = Body->State.Position;
            Body->State.Position = Position;
            Body->State.Center = CollisionFromWorld(Position);
            Body->State.Direction = InDirections(Sent.Direction);
            Body->State.Pose = std::clamp(Sent.Pose, Body->Actor ? 1 : 0, Poses);
            if (Body->Actor)
            {
                Body->Actor->TopPose = std::clamp(Sent.TopPose, 1, Poses);
            }

            if (Body->Turret)
            {
                Body->Turret->Direction = InDirections(Sent.TurretDirection);
            }

            Body->Energy = Sent.Energy;
            Body->Shield = Sent.Shield;
            Body->bInvisible = Sent.bInvisible;
            Body->bPassable = Sent.bPassable;
        }

        // What the host removed goes here too: a body dies in the next step, with its blast and its death's effects but none of its drops, which the host sends.
        for (size_t HostIndex = 0; HostIndex < Snapshot.Removed.size() * 8; ++HostIndex)
        {
            const std::optional<size_t> Index = LocalObject(HostIndex);
            if (!Index || *Index >= Level->Objects.size() || IsPlayerObject(*Index))
            {
                continue;
            }

            const uint8_t Bit = uint8_t(1u << (HostIndex % 8));
            FLevelObject& Object = Level->Objects[*Index];
            Object.bWrecked = HostIndex / 8 < Snapshot.Wrecked.size() && (Snapshot.Wrecked[HostIndex / 8] & Bit) != 0;
            if ((Snapshot.Removed[HostIndex / 8] & Bit) == 0 || Object.bRemoved)
            {
                continue;
            }

            if (FObjectBody* const Body = *Index < SnapshotBodyOf.size() ? SnapshotBodyOf[*Index] : nullptr; Body && !bFirstSnapshot)
            {
                Body->Energy = 0.f;
                Body->bDamaged = true;
            }
            else
            {
                Object.bRemoved = true;
                if (FObjectBody* const Body = *Index < SnapshotBodyOf.size() ? SnapshotBodyOf[*Index] : nullptr)
                {
                    Body->Energy = 0.f;
                }
            }
        }

        bFirstSnapshot = false;
        for (FPickup& Pickup : Pickups)
        {
            Pickup.Takers.clear();
        }

        for (const auto& [HostIndex, Slots] : Snapshot.Takers)
        {
            const std::optional<size_t> Index = LocalObject(HostIndex);
            const auto Pickup = Index ? std::ranges::find(Pickups, *Index, &FPickup::ObjectIndex) : Pickups.end();
            if (Pickup == Pickups.end())
            {
                continue;
            }

            for (const FLevelPlayer& Each : Players)
            {
                if (Each.State && Each.Slot <= Net::MaxPeers && (Slots & (1u << Each.Slot)) != 0)
                {
                    Pickup->Takers.push_back(Each.Index);
                }
            }
        }
    };
    // --coopDummy's ship heads for the local player and thrusts while it is further than a short gap, nearly facing it.
    const auto FollowIntent = [&](const FPlayerState& Self) -> FPlayerIntent
    {
        constexpr float FollowGap = 160.f;
        constexpr float ThrustDirections = 2.f;
        if (!Player || Player->bDying)
        {
            return {};
        }

        const FCollisionPoint Toward{ .X = Player->Position.X - Self.Position.X, .Y = Player->Position.Y - Self.Position.Y };
        const EPlayerTurn Turn = TurnTowardAim(Self, Toward);
        return {
            .bForward = std::hypot(Toward.X, Toward.Y) > FollowGap && AimOffDirections(Self, Toward) <= ThrustDirections,
            .bTurnLeft = Turn == EPlayerTurn::Left,
            .bTurnRight = Turn == EPlayerTurn::Right,
        };
    };
    const auto ReadPlayerIntent = [&]
    {
        // A held strafe drops the turn on its side.
        // The mouse turns toward the sight (InputReadDirection at 0041d7e0); with the absolute command the keyboard's movement keys give a direction, and the player turns toward it and thrusts once facing it.
        bool bSideLeft = ActionDown(EAction::StrafeLeft);
        bool bSideRight = ActionDown(EAction::StrafeRight);
        bool bTurnLeft = false;
        bool bTurnRight = false;
        bool bForwardKey = ActionDown(EAction::Forward);
        bool bBackwardKey = ActionDown(EAction::Backward);
        // Moving the mouse hands the steering to the sight and a turn key hands it back; a demo steers by its records.
        const std::pair<int32_t, int32_t> Mouse = ScreenCursor(Window, GameViewWidth);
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
                    return X >= 0.f && Y >= 0.f && X < GameViewWidth && Y < float(ScreenHeight) && IsAutoAimTarget(Body, *Level) &&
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

        FPlayerIntent Intent{
            .bForward = bForwardKey,
            .bBackward = bBackwardKey,
            .bTurnLeft = bTurnLeft,
            .bTurnRight = bTurnRight,
            .bStrafeLeft = bSideLeft,
            .bStrafeRight = bSideRight,
            .TurnRate = PadTurnRate,
        };
        // The left stick's push sets the top speed and the strafe: thrust only pushes below a tenth of Speed-max, as the low speed relies on.
        if (bPadSteers && GamepadMoveStick())
        {
            Intent.Throttle = GamepadThrottle();
        }

        return Intent;
    };

    // The frame's steps, which a recording's frame end and the frame's step counts come out of for the draw pass.
    bool bRecordedSteps = false;
    std::optional<uint32_t> RecordedDrawStep;
    size_t FrameSteps = 0;
    size_t FrameFullUpdates = 0;
    // A menu is up over a network game's level, which goes on while the local ship waits.
    bool bInMenu = false;
    // The local ship takes no command under the page or a menu, or while a network game's window is out of focus, whose mouse and pad belong to another window.
    const auto IsLocalWaiting = [&] { return !PageText.empty() || bInMenu || glfwGetWindowAttrib(Window, GLFW_FOCUSED) == 0; };
    // The network and the world's steps for the time gone by, which a network game also runs while a menu is up over the level.
    const auto AdvanceWorld = [&]() -> std::optional<FLevelEnd>
    {
            // The network: the host takes in who joined and left and every client's ship; a client follows the host's level and world and sends its own ship.
            if (Coop)
            {
                Coop->Poll();
                constexpr uint32_t ShipPeriodMilliseconds = 16;
                if (Coop->IsHost())
                {
                    for (const uint8_t Slot : Coop->TakeJoined())
                    {
                        const auto Member = std::ranges::find(Coop->GetMembers(), Slot, &FCoopMember::Slot);
                        if (!PlayerInSlot(Slot) && Player && Member != Coop->GetMembers().end())
                        {
                            constexpr float JoinGap = 64.f;
                            if (FLevelPlayer* const Added = AddPlayer(Slot, Member->Name, Player->Position.X + JoinGap, Player->Position.Y))
                            {
                                Added->bRemote = true;
                            }
                        }
                    }

                    for (const uint8_t Slot : Coop->TakeLeft())
                    {
                        if (FLevelPlayer* const Gone = PlayerInSlot(Slot))
                        {
                            Gone->State.reset();
                            Gone->DownTimer.reset();
                            Gone->DeathTimer.reset();
                            Gone->ReviveTime = 0;
                            Gone->DownFxTimer = 0;
                            Gone->bLocalHelping = false;
                            Gone->bNetDead = false;
                            Gone->Object->bRemoved = true;
                        }
                    }

                    RescaleHunters();
                    bPaused = Coop->TakePauseRequests() % 2 != 0 ? !bPaused : bPaused;
                    for (FLevelPlayer& Each : Players)
                    {
                        if (&Each != &Local)
                        {
                            Coop->SendMessages(Each.Slot, Each.Messages.TakeForwarded());
                            Coop->SendVoices(Each.Slot, Each.Voices);
                        }

                        // A ship sent before its owner learnt of its last respawn would put it back where it fell.
                        if (const std::optional<FCoopShip> Ship = Each.bRemote ? Coop->TakeShip(Each.Slot) : std::nullopt; Ship && Ship->Respawns == Each.Respawns)
                        {
                            ApplyShip(Each, *Ship);
                        }
                    }
                }
                else
                {
                    if (Coop->IsLost())
                    {
                        return FLevelEnd{ .Kind = ELevelEnd::Menu };
                    }

                    // Once the host has moved on, what it makes and sends is the next level's, and this level's ship would land there.
                    if (!NextLevel)
                    {
                        if (std::optional<std::string> Next = Coop->TakeLevel())
                        {
                            NextLevel = std::move(*Next);
                        }
                    }

                    if (!NextLevel)
                    {
                        // The host placed its screen messages in a 640-pixel view; this one may be wider.
                        for (auto& [Message, Placement] : Coop->TakeMessages())
                        {
                            if (!Finite(Message.X, Message.Y, Message.VelocityX, Message.VelocityY))
                            {
                                continue;
                            }

                            Message.X += Message.bWorld ? 0.f : float((Messages.ViewWidth - int32_t(ScreenWidth)) / 2);
                            Messages.Add(std::move(Message), Placement);
                        }

                        for (const FVoiceLine& Line : Coop->TakeVoices())
                        {
                            QueueVoice(Line.Voice, Line.Delay, Line.Duration, Line.Hold);
                        }

                        TakeCreated(Coop->TakeCreated());
                        if (const std::optional<FCoopSnapshot> Snapshot = Coop->TakeSnapshot())
                        {
                            TakeSnapshot(*Snapshot);
                        }

                        if (ClockMilliseconds() - ShipAt >= ShipPeriodMilliseconds)
                        {
                            ShipAt = ClockMilliseconds();
                            Coop->SendShip(MakeShip(Local));
                        }
                    }
                }
            }

            // Another player's lines have gone to its machine, or have none to go to, as a client's copies of the others or the dummy.
            for (FLevelPlayer& Each : Players)
            {
                Each.Voices.clear();
            }

            uint32_t RemainingMilliseconds = Clock.Poll(ClockMilliseconds());
            // A network game's world goes on under the page, since the others play on; the reader's ship only waits.
            if (bPaused || (!PageText.empty() && !Coop) || (MenuFadeStep < MenuFadeSteps && !Coop) || LiftFadeStep)
            {
                RemainingMilliseconds = 0;
            }

            if (DemoStep < DemoSteps.size())
            {
                DemoBudget += RemainingMilliseconds;
                RemainingMilliseconds = 0;
            }

            // The draw pass advances by the frame's last step (session +0x101c). Playing a recording, that is the last step of each recorded frame that ends this frame, so the draw pass keeps the recording machine's pace; none ending, nothing advances.
            bRecordedSteps = DemoStep < DemoSteps.size();
            RecordedDrawStep.reset();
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
            FrameSteps = 0;
            FrameFullUpdates = 0;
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
                            if (Inventory.Arms.Slot != Slot)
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
                    for (FLevelPlayer& Each : Players)
                    {
                        Each.Inventory.Arms.bLocked = false;
                    }

                    // The messages of a player other than the local one have no screen to show on.
                    FMessages Unseen;
                    const auto MessagesOf = [&](const FLevelPlayer& Each) -> FMessages& { return &Each == &Local ? Messages : Unseen; };
                    // The dead player's object skips its updates until the timer ends the game (game update result 0).
                    if (DeathTimer && *DeathTimer - int32_t(StepMilliseconds) <= 0)
                    {
                        *DeathTimer -= int32_t(StepMilliseconds);
                        break;
                    }

                    for (FLevelPlayer& Each : Players)
                    {
                        if (!Each.State || !Each.Class)
                        {
                            continue;
                        }

                        FPlayerState& State = *Each.State;
                        FPlayerInventory& Owned = Each.Inventory;
                        const bool bLocal = &Each == &Local;
                        if (Each.DeathTimer)
                        {
                            *Each.DeathTimer -= int32_t(StepMilliseconds);
                            StepDeathDrift(Each.DeathDrift, State, *Level, StepMilliseconds);
                            continue;
                        }

                        // A downed ship coasts to a stop and can still be pushed, but takes no command and no surprise.
                        if (Each.DownTimer)
                        {
                            if (!Each.bRemote)
                            {
                                StepPlayer(State, *Each.Class, {}, StepMilliseconds, *Terrain, *Level, Bodies);
                            }

                            continue;
                        }

                        // The player's update starts with its surprises (FUN_0041d290). The host runs a remote player's too, for what they do to its numbers, weapons and foes; its own machine runs them for the ship's handling and look.
                        if (Combat)
                        {
                            RouteVoices(VoicesOf(Each));
                            StepSurprises(*Combat, *Level, Bodies, State, Each.Index, *Each.Class, Owned, MessagesOf(Each), StepMilliseconds);
                            RouteVoices(nullptr);
                        }

                        // A remote ship moves by what the network says.
                        if (Each.bRemote)
                        {
                            continue;
                        }

                        StepCodeTimeouts(Owned, *Level, MessagesOf(Each), StepMilliseconds);

                        // Only the local player has keys, a mouse and a pad here; until the others' input comes from elsewhere, they follow it.
                        const FPlayerIntent Intent = !bLocal ? FollowIntent(State) : !IsLocalWaiting() ? ReadPlayerIntent() : FPlayerIntent{};
                        Each.bThrustInput = IsThrustIntent(Intent, Owned.Surprises, bFinaleStarted);
                        FPlayerCommand Command = PlayerCommandFromIntent(Intent, Owned.Surprises, bFinaleStarted);
                        // ReplayPlayerInput (00438800) puts the player where the record before the cursor has it, facing its way, with the move as its velocity in collision units, and drives with the replayed input.
                        if (bLocal && Demo && DemoCursor >= 1)
                        {
                            const FDemoRecord& Placed = (*Demo)[DemoCursor - 1];
                            if (State.Position.X != Placed.X || State.Position.Y != Placed.Y)
                            {
                                State.Position = { .X = Placed.X, .Y = Placed.Y };
                                State.Center = CollisionFromWorld(State.Position);
                                const FCollisionPoint Before = CollisionFromWorld(State.PreviousPosition);
                                State.Velocity = { .X = State.Center.X - Before.X, .Y = State.Center.Y - Before.Y };
                            }

                            if (Placed.Direction >= 0 && Placed.Direction < ObjectDirectionCount)
                            {
                                State.Direction = Placed.Direction;
                                State.Pose = State.TargetPose = Placed.Direction * (PlayerPoseCount / ObjectDirectionCount) + 1;
                            }

                            Command = PlayerCommandFromInput(DemoInput);
                            Each.bThrustInput = (DemoInput & PlayerInputForward) != 0;
                        }

                        FMovementClass Movement = *Each.Class;
                        Movement.TurnTimeout = int(float(Movement.TurnTimeout) / Intent.TurnRate);
                        if (Intent.Throttle)
                        {
                            Movement.SpeedMax *= *Intent.Throttle;
                            Command.Strafe *= *Intent.Throttle;
                        }

                        if (const FObjectBody* const Struck = StepPlayer(State, Movement, Command, StepMilliseconds, *Terrain, *Level, Bodies))
                        {
                            RouteVoices(bLocal ? nullptr : &Each.Voices);
                            ReportDoorContact(*Doors, *Struck, State, Local.Inventory, MessagesOf(Each));
                            RouteVoices(nullptr);
                        }

                        if (Combat)
                        {
                            ThrowPlayerBounceSpark(*Combat, State, Owned.Surprises.Active);
                        }

                        // EngineUpdateObjects puts the sound listener where the player stands (SoundSetListener at 0045edb0).
                        if (bLocal)
                        {
                            SetSoundListener(State.Position.X, State.Position.Y, Each.Object->Altitude);
                            if (Combat)
                            {
                                SetVoiceClock(Combat->Clock);
                                StepPlayerVoices(Combat->Clock, Each.bFireInput);
                            }
                        }
                    }

                    // Every player meets the step's bodies, actors, doors, generators, turrets and shots, each as its own target.
                    std::vector<FPlayerTarget> Targets;
                    for (FLevelPlayer& Each : Players)
                    {
                        if (Each.State && Each.Class)
                        {
                            Targets.push_back({
                                .State = *Each.State,
                                .Radius = Each.Class->Radius,
                                .Inventory = Each.Inventory,
                                .ObjectIndex = Each.Index,
                                .Name = &Each == &Local ? std::string_view(Settings.PlayerName) : std::string_view(Each.Name),
                                .Team = &Each == &Local ? nullptr : &Local.Inventory,
                                .Voices = VoicesOf(Each),
                            });
                        }
                    }

                    // EngineRunLevel runs the full EngineUpdateObjects only when Time Warp's counter (session +0x21f0) has run out, then sets it to the divisor (+0x21f4);
                    // the steps between update the player alone, so the rest of the level moves at a quarter of its speed. The local player's Time Warp sets the pace, and on the host any player's.
                    const auto Warped = bPuppet ? Players.end() : std::ranges::find_if(Players, [](const FLevelPlayer& Each) { return Each.State && Each.Inventory.Surprises.WarpDivisor != 0; });
                    FSurpriseState& Warp = Warped != Players.end() ? Warped->Inventory.Surprises : Inventory.Surprises;
                    const bool bFullUpdate = Warp.WarpCounter-- == 0;
                    ++FrameSteps;
                    FrameFullUpdates += bFullUpdate ? 1 : 0;
                    if (bFullUpdate)
                    {
                        Warp.WarpCounter = Warp.WarpDivisor;
                        const std::vector<FCollisionPoint> Pushes = StepObjectBodies(Bodies, StepMilliseconds, *Terrain, *Level, Targets);
                        // The pushes come in the targets' order, which is the players' with a ship.
                        size_t Target = 0;
                        for (FLevelPlayer& Each : Players)
                        {
                            if (!Each.State || !Each.Class)
                            {
                                continue;
                            }

                            FPlayerState& State = *Each.State;
                            const FCollisionPoint Push = Pushes[Target++];
                            State.Velocity.X = float(double(Push.X) + double(State.Velocity.X));
                            State.Velocity.Y = float(double(Push.Y) + double(State.Velocity.Y));
                            State.bPushed = State.bPushed || Push.X != 0.f || Push.Y != 0.f;
                        }
                    }

                    // The bodies' shields rise with the local player's while it lives.
                    for (FLevelPlayer& Each : Players)
                    {
                        if (Each.State && !Each.DeathTimer && !Each.DownTimer)
                        {
                            StepShields(bFullUpdate && &Each == &Local ? std::span<FObjectBody>(Bodies) : std::span<FObjectBody>(), *Level, Each.Inventory);
                        }
                    }

                    if (bFullUpdate && !bFinaleStarted)
                    {
                        StepActors(Combat ? &*Combat : nullptr, Bodies, StepMilliseconds, *Terrain, *Level, Targets);
                    }

                    const auto TakeLift = [&](FDoor& Lift)
                    {
                        RideLift(Lift, Bodies, Local.Inventory);
                        // A starred 3do-file (only "*End of Tower 3*" in the campaign) ends the game instead of loading a level.
                        NextLevel = Lift.NextLevel.starts_with('*') ? Lift.NextLevel : NextLevelPath(LevelPath, Lift);
                        // ObjectUpdateLevelExit drops the queued lines and says Well Done.
                        constexpr uint32_t WellDoneHold = 10000;
                        ClearVoices();
                        if (QueueVoice(EVoice::WellDone, 0, VoiceDuration, WellDoneHold) && GameAudio)
                        {
                            GameAudio->UpdateVoices();
                        }
                    };
                    const auto Standing = [](const FLevelPlayer& Each) { return Each.State && !Each.DownTimer && !Each.DeathTimer; };
                    if (LiftWait && std::ranges::none_of(Players, [&](const FLevelPlayer& Each) { return LiftHolds((*Doors)[*LiftWait], Each); }))
                    {
                        LiftWait.reset();
                    }

                    if (FDoor* const Lift = bFullUpdate ? StepDoors(*Doors, *Level, Bodies, Targets, StepMilliseconds, Messages) : nullptr; Lift && !NextLevel && !DeathTimer && !bPuppet)
                    {
                        // In co-op the lift waits until every standing player is in it, so nobody is taken along from elsewhere; a downed or dead player is not waited for.
                        if (!IsCoop() || std::ranges::all_of(Players, [&](const FLevelPlayer& Each) { return !Standing(Each) || LiftHolds(*Lift, Each); }))
                        {
                            TakeLift(*Lift);
                            LiftWait.reset();
                        }
                        else if (!LiftWait)
                        {
                            constexpr uint32_t LiftColor = 0xffc040;
                            LiftWait = size_t(Lift - Doors->data());
                            const auto Rider = std::ranges::find_if(Players, [&](const FLevelPlayer& Each)
                                { return LiftHolds(*Lift, Each); });
                            const FLevelPlayer& Subject = Rider == Players.end() ? Local : *Rider;
                            SayToPlayers(Subject, Format("The lift waits for the others."), Format("%s is in the lift !\nJoin them to go on.", NameOf(Subject)), LiftColor);
                        }
                    }

                    if (Combat)
                    {
                        // Each player's numbers before the step's shots and blasts, which the finale keeps and the local player's hit flash and log compare against.
                        struct FBefore
                        {
                            float Money = 0.f;
                            float Energy = 0.f;
                            float Shield = 0.f;
                        };
                        std::vector<FBefore> Before;
                        for (const FLevelPlayer& Each : Players)
                        {
                            Before.push_back({ .Money = Each.Inventory.Money });
                        }

                        Combat->Clock += StepMilliseconds;
                        for (size_t Index = 0; Index < Players.size(); ++Index)
                        {
                            Before[Index].Energy = Players[Index].Inventory.Energy;
                            Before[Index].Shield = Players[Index].Inventory.Shield;
                        }

                        if (bFullUpdate && !bFinaleStarted)
                        {
                            StepGenerators(*Combat, *Level, Bodies, Targets, StepMilliseconds);
                        }

                        constexpr uint32_t FireBit = 0x2;
                        for (FLevelPlayer& Each : Players)
                        {
                            if (!Each.State)
                            {
                                continue;
                            }

                            const bool bLiveFire = Each.DownTimer ? false : Each.bRemote ? Each.bNetFire : &Each != &Local || IsLocalWaiting() ? false : Demo ? (DemoInput & FireBit) != 0 : ActionDown(EAction::Fire);
                            Each.bFireInput = bLiveFire;
                            const bool bFire = !Each.Inventory.Surprises.bBlockedMotor && !bFinaleStarted && bLiveFire;
                            if (!Each.DeathTimer && !Each.DownTimer)
                            {
                                // A remote player's own machine moves on from an empty weapon and sends the slot, which the copy here would otherwise flip back and forth against, each switch clearing the weapon's delay.
                                StepPlayerWeapon(*Combat, bFire, *Each.State, *Each.Object, Each.Index, Each.SpriteSize, Each.Inventory, MessagesOf(Each), !Each.bRemote);
                            }
                        }

                        if (bFullUpdate)
                        {
                            if (!bFinaleStarted)
                            {
                                StepTurrets(*Combat, StepMilliseconds, *Terrain, *Level, Bodies, Targets);
                            }

                            StepProjectiles(*Combat, StepMilliseconds, *Terrain, *Level, Bodies, Targets, Messages);
                        }

                        for (FLevelPlayer& Each : Players)
                        {
                            if (!Each.State)
                            {
                                continue;
                            }

                            FPlayerState& State = *Each.State;
                            FPlayerInventory& Owned = Each.Inventory;
                            State.Velocity = { .X = State.Velocity.X + Owned.Shove.X, .Y = State.Velocity.Y + Owned.Shove.Y };
                            Owned.Shove = {};
                            // EngineRunLevel each step: once the fast-kill window closes with the player alive, two or more kills in it pay ((kills - 2) * 5 + 10) * 1000, say so for 8 seconds in red v-bonus font 5, fading, and cheer by the game clock.
                            if (Owned.Arms.FastKillTimer > int32_t(StepMilliseconds))
                            {
                                Owned.Arms.FastKillTimer -= int32_t(StepMilliseconds);
                            }
                            else if (Owned.Energy > 0.f)
                            {
                                Owned.Arms.FastKillTimer = 0;
                                if (Owned.Arms.FastKillCount > 1)
                                {
                                    constexpr int32_t BonusX = 100;
                                    constexpr int32_t BonusRise = 0x66;
                                    constexpr uint32_t BonusLifeMilliseconds = 8000;
                                    constexpr uint32_t BonusFont = 5;
                                    constexpr uint32_t BonusColor = 0xff2010;
                                    constexpr int32_t BonusBlinkMilliseconds = 10;
                                    const int32_t Bonus = ((Owned.Arms.FastKillCount - 2) * 5 + 10) * 1000;
                                    Local.Inventory.Money += float(Bonus);
                                    Local.Inventory.Earned += float(Bonus);
                                    if (&Each == &Local)
                                    {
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
                                }

                                Owned.Arms.FastKillCount = 0;
                            }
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

                        for (size_t Index = 0; Index < Players.size(); ++Index)
                        {
                            FLevelPlayer& Each = Players[Index];
                            FPlayerInventory& Owned = Each.Inventory;
                            const bool bLocal = &Each == &Local;
                            if (!Each.State)
                            {
                                continue;
                            }

                            if (bLocal && (Owned.Money != Before[Index].Money || Owned.Energy != Before[Index].Energy || Owned.Shield != Before[Index].Shield))
                            {
                                std::printf("Energy %.0f, shield %.0f, money %.0f\n", Owned.Energy, Owned.Shield, Owned.Money);
                                std::fflush(stdout);
                            }

                            // Shots and blasts still in flight during the finale leave the players unharmed.
                            if (bFinaleStarted)
                            {
                                Owned.Energy = std::max(Owned.Energy, Before[Index].Energy);
                                Owned.Shield = std::max(Owned.Shield, Before[Index].Shield);
                            }

                            // Measured before the cheats refill the player, so god mode still shows its hits. A quarter of the shield or more is the full flash.
                            if (const float Lost = (Before[Index].Energy - Owned.Energy) + (Before[Index].Shield - Owned.Shield); bLocal && Lost > 0.f)
                            {
                                constexpr float FullFlashShare = 0.25f;
                                constexpr float MinHitFlash = 0.35f;
                                const float FullFlashLoss = std::max(1.f, Owned.ShieldMax * FullFlashShare);
                                HitFlash = std::max(HitFlash, std::clamp(Lost / FullFlashLoss, MinHitFlash, 1.f));
                            }

                            if (bLocal && !Demo)
                            {
                                ApplyCheats(Cheats, Owned);
                            }

                            // Spent energy kills the player like any object: its explosions go off and the object stays hidden. In co-op the player is down instead.
                            if (!Each.DeathTimer && !Each.DownTimer && Owned.Energy <= 0.f && IsCoop() && !bPuppet)
                            {
                                constexpr int32_t DownMilliseconds = 30000;
                                constexpr uint32_t DownColor = 0xff4020;
                                Each.DownTimer = DownMilliseconds;
                                Each.ReviveTime = 0;
                                Each.State->bDying = true;
                                Owned.Energy = 0.f;
                                SpawnDownBurst(*Combat, Each.State->Position, float(Each.Object->Altitude));
                                if (bLocal)
                                {
                                    if (GameAudio)
                                    {
                                        GameAudio->StopMotor();
                                        GameAudio->PlayFinaleFlash();
                                    }

                                    constexpr uint32_t DownVoiceDelay = 250;
                                    constexpr uint32_t DownVoiceDuration = 1500;
                                    constexpr uint32_t DownVoiceHold = 3000;
                                    QueueVoice(EVoice::Help, DownVoiceDelay, DownVoiceDuration, DownVoiceHold);
                                }

                                SayToPlayers(Each, Format("You are down !\nStay close to a teammate\nto get back up."), Format("%s is down !\nGet close to bring them back.", NameOf(Each)), DownColor);
                            }

                            if (!Each.DeathTimer && !Each.DownTimer && Owned.Energy <= 0.f && (!bPuppet || Each.bNetDead))
                            {
                                ExplodePlayer(*Combat, Each.State->Position, Each.Object->Altitude, Each.Index);
                                Each.Object->bRemoved = true;
                                Each.DeathTimer = DeathMilliseconds;
                                Each.State->bDying = true;
                                if (bLocal && GameAudio)
                                {
                                    GameAudio->PlayDeath();
                                    GameAudio->StopMotor();
                                }

                                // With Gamma FX the screen turns red until the game ends.
                                constexpr int32_t DeathRed = 0x50;
                                if (bLocal && Settings.Details.bGammaFx)
                                {
                                    Owned.Surprises.Gamma = { DeathRed, 0, 0 };
                                }
                            }
                        }

                        // A downed player comes back after a teammate has stayed close for two seconds, or by itself where the team last saved once its time is up.
                        // With every player down at once the team is lost: each downed ship dies as a lone player's does, and the local one's death ends the game.
                        constexpr float ReviveRange = 100.f;
                        constexpr int32_t ReviveMilliseconds = 2000;
                        constexpr uint32_t DownFxIntervalMilliseconds = 450;
                        constexpr float ReviveEnergyShare = 0.3f;
                        constexpr float RespawnEnergyShare = 0.5f;
                        constexpr uint32_t BackColor = 0x80ff20;
                        const bool bTeamLost = !bPuppet && IsCoop() && std::ranges::none_of(Players, Standing) && std::ranges::any_of(Players, [](const FLevelPlayer& Each) { return Each.State && Each.DownTimer.has_value(); });
                        for (FLevelPlayer& Each : Players)
                        {
                            if (!Each.DownTimer || !Each.State)
                            {
                                Each.ReviveTime = 0;
                                Each.DownFxTimer = 0;
                                Each.bLocalHelping = false;
                                continue;
                            }

                            FPlayerState& State = *Each.State;
                            FPlayerInventory& Owned = Each.Inventory;
                            const bool bWasHelping = Each.ReviveTime > 0;
                            const bool bHelped = std::ranges::any_of(Players, [&](const FLevelPlayer& Other)
                            {
                                return &Other != &Each && Standing(Other) && std::hypot(Other.State->Position.X - State.Position.X, Other.State->Position.Y - State.Position.Y) <= ReviveRange;
                            });
                            const bool bLocalNowHelping = &Local != &Each && Standing(Local) && std::hypot(Local.State->Position.X - State.Position.X, Local.State->Position.Y - State.Position.Y) <= ReviveRange;
                            if (GameAudio)
                            {
                                if (!bWasHelping && bHelped && (&Each == &Local || bLocalNowHelping))
                                {
                                    GameAudio->PlayReviveStart();
                                }
                                else if (bWasHelping && !bHelped && (&Each == &Local || Each.bLocalHelping))
                                {
                                    GameAudio->PlayReviveAbort();
                                }
                            }

                            Each.bLocalHelping = bLocalNowHelping;
                            Each.ReviveTime = bHelped ? std::min(ReviveMilliseconds, Each.ReviveTime + int32_t(StepMilliseconds)) : 0;
                            Each.DownFxTimer += StepMilliseconds;
                            if (Combat && Each.Object && Each.DownFxTimer >= DownFxIntervalMilliseconds)
                            {
                                Each.DownFxTimer %= DownFxIntervalMilliseconds;
                                SpawnDownSpark(*Combat, State.Position, float(Each.Object->Altitude));
                            }

                            if (bPuppet)
                            {
                                continue;
                            }

                            const bool bLocal = &Each == &Local;
                            if (bTeamLost)
                            {
                                Each.DownTimer.reset();
                                ExplodePlayer(*Combat, State.Position, Each.Object->Altitude, Each.Index);
                                Each.Object->bRemoved = true;
                                Each.DeathTimer = DeathMilliseconds;
                                if (bLocal && GameAudio)
                                {
                                    GameAudio->PlayDeath();
                                    GameAudio->StopMotor();
                                }

                                constexpr int32_t DeathRed = 0x50;
                                if (bLocal && Settings.Details.bGammaFx)
                                {
                                    Owned.Surprises.Gamma = { DeathRed, 0, 0 };
                                }

                                continue;
                            }

                            *Each.DownTimer -= int32_t(StepMilliseconds);
                            const bool bRevived = Each.ReviveTime >= ReviveMilliseconds;
                            if (!bRevived && *Each.DownTimer > 0)
                            {
                                continue;
                            }

                            if (!bRevived)
                            {
                                State.Position = State.PreviousPosition = TeamRespawn;
                                State.Center = CollisionFromWorld(TeamRespawn);
                                State.Velocity = {};
                                ++Each.Respawns;
                            }

                            if (bRevived && GameAudio && (bLocal || Each.bLocalHelping))
                            {
                                GameAudio->PlayReviveComplete();
                            }

                            Each.DownTimer.reset();
                            Each.ReviveTime = 0;
                            Each.bLocalHelping = false;
                            State.bDying = false;
                            Owned.Energy = Owned.EnergyMax * (bRevived ? ReviveEnergyShare : RespawnEnergyShare);
                            SayToPlayers(Each, Format("Back in the fight !"), Format("%s is back !", NameOf(Each)), BackColor);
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

                        // Hunters born during the level toughen as the placed ones did.
                        if (HunterScale != 1.f)
                        {
                            for (FObjectBody& Body : Bodies)
                            {
                                if (std::ranges::contains(Combat->CreatedObjects, Body.ObjectIndex))
                                {
                                    ScaleHunters(std::span(&Body, 1), HunterScale);
                                }
                            }
                        }

                        Combat->CreatedObjects.clear();
                    }

                    for (FLevelPlayer& Each : Players)
                    {
                        const bool bLocal = &Each == &Local;
                        RouteVoices(VoicesOf(Each));
                        const size_t Collected = !bPuppet && Each.State && Each.Class && !Each.DeathTimer && !Each.DownTimer
                            ? CollectPickups(*Each.State, *Each.Class, Each.Inventory, Pickups, *Level, bLocal ? Messages : Each.Messages, Combat ? &*Combat : nullptr, Each.Index, ActivePlayers(),
                                  bLocal ? nullptr : &Local.Inventory)
                            : 0;
                        RouteVoices(nullptr);
                        Each.Collected += uint32_t(Collected);
                        if (Collected != 0 && bLocal)
                        {
                            if (GameAudio)
                            {
                                GameAudio->PlayPickup();
                            }

                            std::printf("Energy %.0f, shield %.0f, money %.0f\n", Inventory.Energy, Inventory.Shield, Inventory.Money);
                            std::fflush(stdout);
                        }
                    }

                    const float CashBeforePlot = Inventory.Money;
                    if (!bPuppet && StepSavingPlots(Saving, SavingPlots, *Level, *Player, PlayerClass->Radius, Inventory, Messages, ClockMilliseconds(), Settings.PlayerName))
                    {
                        if (GameAudio && Inventory.Money != CashBeforePlot)
                        {
                            GameAudio->PlayMoney();
                        }

                        SyncObjects();
                        PendingSave = CurrentSession();
                        TeamRespawn = Player->Position;
                        Renderer.RequestCapture(ThumbnailWidth, ThumbnailHeight);
                    }

                    // The update pass of MessagesUpdate (004315f0) follows the game update.
                    Messages.Update(int32_t(StepMilliseconds), 0, 0, nullptr);

                    // The update pass after each step uses the view the previous frame scrolled to.
                    const FViewCells View = ViewCellsAround(int(std::floor(CameraX)), int(std::floor(CameraY)), int(GameViewWidth), *Level);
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

            // The host sends its world some twenty times a second.
            constexpr uint32_t SnapshotPeriodMilliseconds = 50;
            if (Coop && Coop->IsHost() && ClockMilliseconds() - SnapshotAt >= SnapshotPeriodMilliseconds)
            {
                SnapshotAt = ClockMilliseconds();
                SendWorld();
            }

        return std::nullopt;
    };
    // A network game goes on under a menu or screen, which closes when the level ends there: the host lost, a lift taken or the game over.
    const auto OverWorld = [&](const auto& Run) -> std::optional<FLevelEnd>
    {
        std::optional<FLevelEnd> EndUnderMenu;
        if (Coop)
        {
            bInMenu = true;
            WorldUnderMenu = [&]
            {
                EndUnderMenu = AdvanceWorld();
                return EndUnderMenu || NextLevel || (DeathTimer && *DeathTimer <= 0);
            };
        }

        Run();
        WorldUnderMenu = nullptr;
        bWorldEndedUnderMenu = false;
        bInMenu = false;
        return EndUnderMenu;
    };

    while (!glfwWindowShouldClose(Window) && !bWorldEndedUnderMenu)
    {
        PollEvents(Window);
        GameViewWidth = LevelViewWidth();
        Messages.ViewWidth = int32_t(GameViewWidth);
        if (Combat)
        {
            Combat->ViewWidth = GameViewWidth;
        }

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
            // A network game's pause is the host's, which any player may ask for.
            else if (Coop && !Coop->IsHost())
            {
                Coop->RequestPause();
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

                // The menu's own loop leaves the motor and the weapon in hand alone, which would go on as they were; they start again with the level.
                if (GameAudio)
                {
                    GameAudio->StopLevelChannels();
                }

                std::optional<ELevelEnd> End;
                const std::optional<FLevelEnd> EndUnderMenu = OverWorld([&]
                {
                    FRandom MenuRandom;
                    const std::optional<ELevelEnd> Chosen = RunGameMenu(Window, Renderer, *MenuArt, *MenuSheets, Combat ? Combat->Random : MenuRandom, Settings, !bPuppet && Session.has_value());
                    End = bWorldEndedUnderMenu ? std::nullopt : Chosen;
                    // MenuGame fades its backdrop out however it closes, with fade.wav unless the game ends, and only a resumed game fades back in.
                    if (End != ELevelEnd::Quit)
                    {
                        FadeMenuBackdrop(Window, Renderer, *MenuArt, *MenuSheets, Settings.Details.bGammaFx, !End);
                    }
                });
                if (EndUnderMenu)
                {
                    return *EndUnderMenu;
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
                    // Unlike the original, the difficulty can change during a game, and takes over at once.
                    ApplyDifficulty(Settings.Difficulty(), *Combat, Bodies, Inventory, false);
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
            // A co-op client goes only where the host does.
            if (bNextPressed && !DebugLevels.empty() && !bPuppet)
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
            const bool bPreviousWeaponNow = IsPreviousWeaponDown(Settings.Controls());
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
                    if (WeaponKeysNow[Slot] && !WeaponKeysDown[Slot] && Inventory.Arms.Slot != Slot && !bFinaleStarted)
                    {
                        SelectPlayerWeapon(*Combat, Slot, Inventory, Messages);
                    }
                }

                // LB or the wheel steps back through the weapons, which the original cannot.
                if (bPreviousWeaponNow && !bPreviousWeaponDown)
                {
                    SelectPlayerWeapon(*Combat, PreviousPlayerWeaponSlot(*Combat, Inventory), Inventory, Messages);
                }
            }

            bPreviousWeaponDown = bPreviousWeaponNow;
            WeaponKeysDown = WeaponKeysNow;
        }

        if (std::optional<FLevelEnd> End = AdvanceWorld())
        {
            return *End;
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
            const int ViewWidth = int(GameViewWidth);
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

        CameraX = std::clamp(CameraX, 0.0, std::max(0.0, double(MapWidth - GameViewWidth)));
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
        AnimateActors(ActorAnimations, Bodies, *Level, *Objects, ViewCellsAround(int(std::floor(CameraX)), int(std::floor(CameraY)), int(GameViewWidth), *Level),
            int32_t(DrawStepMilliseconds));
        SyncGeneratorLights(PlacedAnimations, *Objects, Bodies);
        StepPlacedAnimations(PlacedAnimations, *Objects, *Level, ViewCellsAround(int(std::floor(CameraX)), int(std::floor(CameraY)), int(GameViewWidth), *Level), int32_t(DrawStepMilliseconds), true);
        UpdateObjectSprites(*Objects, *Level, ActorAnimations, *Doors, PlacedAnimations);
        for (FLevelPlayer& Each : Players)
        {
            if (!Each.State || !Each.Object)
            {
                continue;
            }

            // The player's 48 poses are the frames of the rot animation that follows its 24 direction animations; odd poses match them.
            const size_t RotAnimation = size_t(Each.Object->GafIndex - 1 + ObjectDirectionCount);
            for (FObjectSprite& Sprite : Objects->Sprites)
            {
                const std::vector<Gaf::FAnimation>& Animations = Objects->Animations[Sprite.SheetIndex];
                if (Sprite.ObjectIndex == Each.Index && !Sprite.bShadow && RotAnimation < Animations.size() &&
                    Animations[RotAnimation].Frames.size() == size_t(PlayerPoseCount))
                {
                    Sprite.Frame = Animations[RotAnimation].Frames[size_t(Each.State->Pose - 1)];
                    const std::vector<FSpriteFrame>& Frames = Objects->Sheets[Sprite.SheetIndex].Frames;
                    if (Sprite.Frame.BitmapIndex != 0 && Sprite.Frame.BitmapIndex <= Frames.size())
                    {
                        const FSpriteFrame& Bitmap = Frames[Sprite.Frame.BitmapIndex - 1];
                        Each.SpriteSize = float(std::min(Bitmap.Width, Bitmap.Height));
                    }
                }
            }
        }

        if (!Glides.empty())
        {
            const uint32_t Now = ClockMilliseconds();
            for (FObjectSprite& Sprite : Objects->Sprites)
            {
                if (const auto Glide = Glides.find(Sprite.ObjectIndex); Glide != Glides.end())
                {
                    const FLevelObject& Object = Level->Objects[Sprite.ObjectIndex];
                    const FCollisionPoint Drawn = GlideAt(Glide->second, Now);
                    Sprite.X += Drawn.X - Object.X;
                    Sprite.Y += Drawn.Y - Object.Y;
                }
            }
        }

        // ShieldAlarmUpdate (0043e370), each frame: with the panel in mode 0 or 1 and the shield at 1% or less, shield-alarm.wav sounds once a second and, with HUD Green Info, "DANGER : SHIELD IS LOW" stays up at 100, 100; the other modes show the bars' own warning.
        constexpr int32_t ShieldNoteX = 100;
        constexpr int32_t ShieldNoteY = 100;
        if (Local.DownTimer)
        {
            Messages.RemoveAt(ShieldNoteX, ShieldNoteY);
        }
        else if (Player && Panel && !DeathTimer && Panel->GetMode() <= 1)
        {
            constexpr float AlarmRatio = 0.01f;
            constexpr int32_t AlarmPeriodMilliseconds = 1000;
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
            // The port silences the motor and the weapon in hand under the pause; both start again with the game.
            if (bPaused)
            {
                GameAudio->StopLevelChannels();
            }
            else if (Inventory.Energy > 0.f && !NextLevel)
            {
                GameAudio->UpdateMotor(*Player, PlayerClass->ThrustMax, Inventory.Surprises.bBlockedMotor, bThrustInput);
            }

            // ObjectsUpdateWeaponSounds (0043df70): object flag 2 is the trigger, which a jammed weapon, a blocked motor and invisibility clear.
            if (Combat && !bPaused && Inventory.Arms.Slot >= 1 && Inventory.Arms.Slot <= Combat->PlayerWeapons.size())
            {
                if (HeardWeaponSwitches && *HeardWeaponSwitches != Inventory.Arms.Switches)
                {
                    // PlayerSelectWeapon also names the slot: Gun for slot 1 through Mine for slot 9.
                    GameAudio->PlayWeaponSwitch();
                    constexpr size_t NamedSlots = 9;
                    constexpr uint32_t SlotVoiceDelay = 750;
                    constexpr uint32_t SlotVoiceDuration = 500;
                    if (Inventory.Arms.Slot >= 1 && Inventory.Arms.Slot <= NamedSlots)
                    {
                        QueueVoice(EVoice(size_t(EVoice::Gun) + Inventory.Arms.Slot - 1), SlotVoiceDelay, SlotVoiceDuration, 0);
                    }
                }

                HeardWeaponSwitches = Inventory.Arms.Switches;
                const FWeaponClass& Weapon = Combat->Weapons[Inventory.Arms.Weapon.Weapon];
                const FAmmoStock* const Stock = PlayerSlotAmmo(*Combat, Inventory);
                const bool bFiring = bFireInput && !DeathTimer && Inventory.Surprises.JammedWeapon != Inventory.Arms.Weapon.Weapon &&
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
                    const FSoundEmitter Emitter{
                        .X = Body.State.Position.X,
                        .Y = Body.State.Position.Y,
                        .Altitude = Level->Objects[Body.ObjectIndex].Altitude,
                        .ChannelMask = Weapon.SoundChannelMask,
                        .Priority = Weapon.SoundPriority,
                    };
                    GameAudio->UpdateObjectWeapon(Weapon, State->bSoundFiring, State->SoundTrack, State->bSoundTrigger && !Body.State.bInvisible, Stock->Count, Emitter);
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

        if (!Renderer.BeginFrame(GameViewWidth))
        {
            glfwWaitEventsTimeout(0.1);
            continue;
        }

        const int OriginX = int(std::floor(CameraX));
        const int OriginY = int(std::floor(CameraY));
        // A big blast is an explosion animation (explosion, explosion00, explosion01), as opposed to the impacts, sparks and smoke.
        const auto IsBigBlast = [&](const FEffect& Effect) { return Effect.Frame != 0 && Combat->EffectClasses[Effect.ClassIndex].Animation.Name.starts_with("explosion"); };
        // The port's blast shake, the closer the harder: a new shock wave shakes the view, as a destroyed vehicle, a mine or a grenade sends one (the shck animation),
        // and a new big blast alone, as debris or a rocket's hit makes, only nudges it.
        constexpr float ShockShake = 2.f;
        if (Combat && Player)
        {
            constexpr float ShockRange = 640.f;
            constexpr float NudgeShake = 0.5f;
            constexpr float NudgeRange = 400.f;
            for (const FEffect& Effect : Combat->Effects)
            {
                const bool bShock = Effect.Frame == 1 && Combat->EffectClasses[Effect.ClassIndex].Animation.Name == "shck";
                if (bShock || (Effect.Frame == 1 && IsBigBlast(Effect)))
                {
                    const float Distance = std::hypot(Effect.Position.X - Player->Position.X, Effect.Position.Y - Player->Position.Y);
                    const float Near = std::max(0.f, 1.f - Distance / (bShock ? ShockRange : NudgeRange));
                    BlastShake = std::max(BlastShake, (bShock ? ShockShake : NudgeShake) * Near);
                }
            }
        }

        float ShakeX = 0.f;
        float ShakeY = 0.f;
        if (BlastShake > 0.f)
        {
            // A full shock's shake fades over ShakeMilliseconds, a nudge sooner.
            constexpr float ShakeMilliseconds = 180.f;
            constexpr float ShakePeriodMilliseconds = 45.f;
            constexpr float ShakeFullDrop = ShockShake;
            constexpr float TwoPi = 6.2831853f;
            const float Phase = float(ClockMilliseconds()) / ShakePeriodMilliseconds * TwoPi;
            ShakeX = BlastShake * std::sin(Phase);
            ShakeY = BlastShake * std::cos(Phase * 1.3f) * 0.5f;
            BlastShake = std::max(0.f, BlastShake - ShakeFullDrop * float(DrawStepMilliseconds) / ShakeMilliseconds);
        }

        Renderer.SetViewShift(float(OriginX - CameraX) + ShakeX, float(OriginY - CameraY) + ShakeY);
        const uint32_t ClampedOriginX = uint32_t(std::max(0, OriginX));
        const uint32_t ClampedOriginY = uint32_t(std::max(0, OriginY));
        const uint32_t FirstX = ClampedOriginX / BlockWidth;
        const uint32_t FirstY = ClampedOriginY / BlockHeight;
        const uint32_t EndX = std::min(Level->GridWidth, (ClampedOriginX + uint32_t(GameViewWidth) - 1) / BlockWidth + 1);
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
                AddDecorSprites(Sprites, Combat->DecorAnimations, *Objects, ViewCellsAround(OriginX, OriginY, int(GameViewWidth), *Level));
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
            for (FLevelPlayer& Each : Players)
            {
                if (std::exchange(Each.Inventory.bHit, false))
                {
                    Each.HitClock = Combat->Clock;
                }

                uint32_t Red = 0;
                if (Each.HitClock)
                {
                    const uint32_t Since = Combat->Clock - *Each.HitClock;
                    Red = Since < HitGlowMilliseconds ? (HitGlowMilliseconds - Since) >> HitGlowShift : 0;
                    Each.HitClock = Since < HitGlowMilliseconds ? Each.HitClock : std::nullopt;
                }

                // A downed ship pulses red until it is back.
                constexpr double DownPulseStrength = 120.;
                if (Each.DownTimer)
                {
                    Red = std::max(Red, uint32_t(std::abs(std::sin(double(Combat->Clock) * PulseRadiansPerMillisecond) * DownPulseStrength)));
                }

                const uint32_t Green = Each.Inventory.ShieldUpStep != 0.f ? uint32_t(std::abs(int32_t(std::sin(double(Combat->Clock) * PulseRadiansPerMillisecond) * PulseStrength))) : 0;
                for (FObjectSprite& Sprite : Sprites)
                {
                    if (Sprite.ObjectIndex == Each.Index && !Sprite.bShadow)
                    {
                        Sprite.Specular = Red << RedShift | Green << GreenShift;
                    }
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
        // Every co-op player has them; only the local one fades, the others show while visible.
        for (const FLevelPlayer& Each : Players)
        {
            const std::optional<FPlayerState>& Ship = Each.State;
            if (!Ship || !Each.Class || (&Each == &Local ? PlayerFade < FullFade : Ship->bInvisible))
            {
                continue;
            }

            const auto Shadow = Objects->SheetIndices.find(Each.Object->ShadowGafPath);
            const auto Body = std::ranges::find_if(Sprites, [&](const FObjectSprite& Sprite) { return Sprite.ObjectIndex == Each.Index && !Sprite.bShadow; });
            if (Shadow != Objects->SheetIndices.end() && Body != Sprites.end())
            {
                const std::vector<Gaf::FAnimation>& Animations = Objects->Animations[Shadow->second];
                const FObjectSprite Base = *Body;
                const auto Layer = [&](const size_t Animation, const ESpriteBlend Blend, const uint32_t Diffuse)
                {
                    FObjectSprite Sprite = Base;
                    Sprite.SheetIndex = Shadow->second;
                    const bool bShown = Animation <= Animations.size() && size_t(Ship->Pose) <= Animations[Animation - 1].Frames.size();
                    Sprite.Frame = bShown ? Animations[Animation - 1].Frames[size_t(Ship->Pose - 1)] : Gaf::FAnimationFrame{};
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
                const float ThrustMax = Each.Class->ThrustMax;
                const bool bGlow = Settings.Details.bReactorFx && Ship->ReactorMilliseconds != 0 && Ship->Speed > 0.f && ThrustMax > 0.f;
                const uint32_t Grey = bGlow ? uint32_t(int64_t(double(Ship->Speed) * FullGrey / double(ThrustMax))) & ChannelMask : 0;
                if (bGlow)
                {
                    After.push_back(Layer(ReactorGlowAnimation, ESpriteBlend::Additive, Grey * GreyChannels));
                }

                if (!Each.Inventory.Surprises.bBlockedMotor && !Settings.Details.bLowDetails)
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

        // The port's outlines of the player and the live hunters where the terrain covers them, each object's tint or none; a fading or invisible object keeps none, so it stays hidden.
        constexpr uint32_t PlayerOutline = 0x5ad2ff;
        constexpr uint32_t EnemyOutline = 0xff5a46;
        std::vector<uint32_t> OutlineTints(Level->Objects.size(), 0);
        if (Renderer.CanOutline())
        {
            if (Player && PlayerIndex < OutlineTints.size() && PlayerFade >= FullFade)
            {
                OutlineTints[PlayerIndex] = PlayerOutline;
            }

            for (const FObjectBody& Body : Bodies)
            {
                if (Body.ObjectIndex < OutlineTints.size() && IsAutoAimTarget(Body, *Level) && (Body.ObjectIndex >= ObjectFades.size() || ObjectFades[Body.ObjectIndex] >= FullFade))
                {
                    OutlineTints[Body.ObjectIndex] = EnemyOutline;
                }
            }
        }

        // Only an outlined object's opaque body parts, not its shadow or its additive glows and lights.
        const auto IsOutlined = [&](const FObjectSprite& Sprite)
        { return !Sprite.bShadow && Sprite.Blend == ESpriteBlend::Opaque && Sprite.ObjectIndex < OutlineTints.size() && OutlineTints[Sprite.ObjectIndex] != 0; };
        bool bRedrawUncovered = false;
        // A pack the local player took is gone for it while the others still have theirs.
        std::vector<bool> TakenHere(Level->Objects.size());
        for (const FPickup& Pickup : Pickups)
        {
            TakenHere[Pickup.ObjectIndex] = std::ranges::contains(Pickup.Takers, Local.Index);
        }

        const auto DrawObject = [&](const FObjectSprite& Sprite, const uint32_t OutlineTint = 0)
        {
            const Gaf::FAnimationFrame& Frame = Sprite.Frame;
            if (Frame.BitmapIndex == 0 || (Sprite.ObjectIndex != NoObjectIndex && (Level->Objects[Sprite.ObjectIndex].bRemoved || TakenHere[Sprite.ObjectIndex])))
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
            if (OutlineTint != 0)
            {
                Renderer.DrawSprite(Objects->Sheets[Sprite.SheetIndex], Frame.BitmapIndex - 1, X + OffsetX, Y + OffsetY, Frame.bMirrorX, Frame.bMirrorY, ESpriteBlend::Alpha,
                    Scale.X, Scale.Y, UINT32_MAX, OutlineTint, 0, 1.f, Sprite.Rotation, X, Y);
                return;
            }

            // An outlined object's body unmarks the stencil under it, so only the terrain drawn after it marks what covers it.
            const bool bOutlined = IsOutlined(Sprite) && !bRedrawUncovered;
            if (bOutlined)
            {
                Renderer.SetStencilMode(EStencilMode::ClearEntity);
            }

            Renderer.DrawSprite(Objects->Sheets[Sprite.SheetIndex], Frame.BitmapIndex - 1, X + OffsetX, Y + OffsetY,
                Frame.bMirrorX, Frame.bMirrorY, bFadingPlayer || bFadingObject || Sprite.Alpha < 1.f ? ESpriteBlend::Alpha : Sprite.Blend, Scale.X, Scale.Y, UINT32_MAX, Diffuse,
                Sprite.Specular, bFadingPlayer ? PlayerAlpha : bFadingObject ? float(ObjectFade) * FadeAlphaStep : Sprite.Alpha, Sprite.Rotation, X, Y);
            if (bOutlined)
            {
                Renderer.SetStencilMode(EStencilMode::Off);
            }
        };
        const auto DrawMapRow = [&](const int64_t Row, const std::optional<int32_t> Depth)
        {
            if (Row < FirstY || Row >= EndY)
            {
                return;
            }

            // LevelDrawTerrainRow at 0041fd40 leaves the first two planes in the background cache.
            Renderer.SetStencilMode(EStencilMode::MarkTerrain);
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

            Renderer.SetStencilMode(EStencilMode::Off);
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
        // The port's blast light: a warm glow on the ground under each big blast, fading with its animation; walls and bodies drawn after it stay unlit.
        if (Combat)
        {
            constexpr float LightRadius = 110.f;
            constexpr float GroundFlatten = 0.6f;
            constexpr float LightPeak = 0.55f;
            constexpr uint32_t LightColor = 0xffc080;
            const float SheetSize = float(LightSheet.Frames.front().Width);
            for (const FEffect& Effect : Combat->Effects)
            {
                const FEffectClass& Class = Combat->EffectClasses[Effect.ClassIndex];
                if (!IsBigBlast(Effect) || Class.Animation.Frames.empty())
                {
                    continue;
                }

                const float Left = 1.f - float(Effect.Frame - 1) / float(Class.Animation.Frames.size());
                const float Radius = LightRadius * (Class.Stretch > 0.f ? Class.Stretch : 1.f);
                Renderer.DrawSprite(LightSheet, 0, Effect.Position.X - float(OriginX) - Radius, Effect.Position.Y - float(OriginY) - Radius * GroundFlatten, false, false,
                    ESpriteBlend::Screen, 2.f * Radius / SheetSize, 2.f * Radius * GroundFlatten / SheetSize, UINT32_MAX, ModulateColor(LightColor, GreyLevel(Left * Left * LightPeak)));
            }
        }

        // The port's co-op rings, after Sacred's: a flattened ring on the ground under every other player's ship, its outer band the shield left and its inner
        // band the energy in the panel's red and green, filled clockwise from the top; a downed ship's ring is all dark red. Walls and bodies drawn after it cover it.
        if (IsCoop())
        {
            if (!RingSheet)
            {
                std::vector<std::vector<uint32_t>> Frames = MakeRingFrames(EnergyRingBand);
                std::ranges::move(MakeRingFrames(ShieldRingBand), std::back_inserter(Frames));
                RingSheet = Renderer.CreateImageSheet(RingFrameWidth, RingFrameHeight, Frames);
            }

            constexpr uint32_t EnergyColor = 0x58c858;
            constexpr uint32_t ShieldColor = 0xd84a38;
            constexpr float DrawScale = 1.f / RingScale;
            // Seen through, so the ring stays a hint on the ground rather than a target; a downed ring pulses brighter so it reads against dark terrain.
            constexpr float RingAlpha = 0.7f;
            constexpr float DownRingAlpha = 0.9f;
            constexpr uint32_t DownPulseMilliseconds = 700;
            constexpr float DownTwoPi = 6.2831853f;
            constexpr float ReviveDuration = 2000.f;
            const float DownPulse = 0.5f - 0.5f * std::cos(float(ClockMilliseconds() % DownPulseMilliseconds) / float(DownPulseMilliseconds) * DownTwoPi);
            const uint32_t DownRingColor = (uint32_t(std::lround(128.f + 127.f * DownPulse)) << 16)
                | (uint32_t(std::lround(24.f + 24.f * DownPulse)) << 8)
                | uint32_t(std::lround(16.f + 16.f * DownPulse));
            const auto Band = [&](const FCollisionPoint Center, const size_t FirstFrame, const float Share, const uint32_t Color, const float Alpha)
            {
                const size_t Step = size_t(std::lround(std::clamp(Share, 0.f, 1.f) * float(RingSteps)));
                const float X = Center.X - float(OriginX) - float(RingFrameWidth) * DrawScale * 0.5f;
                const float Y = Center.Y - float(OriginY) - float(RingFrameHeight) * DrawScale * 0.5f;
                Renderer.DrawSprite(*RingSheet, FirstFrame + Step, X, Y, false, false, ESpriteBlend::SoftAlpha, DrawScale, DrawScale, UINT32_MAX, Color, 0, Alpha);
            };
            for (const FLevelPlayer& Each : Players)
            {
                if ((&Each == &Local && !Each.DownTimer) || !Each.State || Each.DeathTimer || Each.State->bInvisible)
                {
                    continue;
                }

                // A networked ship's ring glides with its drawing.
                const auto Glide = Glides.find(Each.Index);
                const FCollisionPoint Center = Glide != Glides.end() ? GlideAt(Glide->second, ClockMilliseconds()) : Each.State->Position;
                const FPlayerInventory& Owned = Each.Inventory;
                constexpr size_t ShieldFrames = RingSteps + 1;
                if (Each.DownTimer)
                {
                    const float ReviveShare = float(Each.ReviveTime) / ReviveDuration;
                    Band(Center, 0, ReviveShare, EnergyColor, DownRingAlpha);
                    Band(Center, ShieldFrames, 1.f, DownRingColor, DownRingAlpha);
                }
                else
                {
                    Band(Center, 0, Owned.EnergyMax > 0.f ? Owned.Energy / Owned.EnergyMax : 0.f, EnergyColor, RingAlpha);
                    Band(Center, ShieldFrames, Owned.ShieldMax > 0.f ? Owned.Shield / Owned.ShieldMax : 0.f, ShieldColor, RingAlpha);
                }
            }
        }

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
        // The port redraws an outlined player's body only where no terrain covers it, and leaves its glows as the level drew them in the lit window around it,
        // so the player no longer shows through the terrain in front of it.
        if (Player && Inventory.Surprises.Active == ESurprise::Darken)
        {
            DrawDarkness(*Player, OriginX, OriginY);
            const bool bPlayerOutlined = PlayerIndex < OutlineTints.size() && OutlineTints[PlayerIndex] != 0;
            for (const FObjectSprite& Sprite : Sprites)
            {
                if (Sprite.bShadow)
                {
                    continue;
                }

                if (Sprite.ObjectIndex == PlayerIndex && bPlayerOutlined)
                {
                    if (IsOutlined(Sprite))
                    {
                        bRedrawUncovered = true;
                        Renderer.SetStencilMode(EStencilMode::Uncovered);
                        DrawObject(Sprite);
                        Renderer.SetStencilMode(EStencilMode::Off);
                        bRedrawUncovered = false;
                    }
                }
                else if (Sprite.ObjectIndex == PlayerIndex || (Sprite.ObjectIndex < LightObjects.size() && LightObjects[Sprite.ObjectIndex]))
                {
                    DrawObject(Sprite);
                }
            }
        }

        // The port's outlines over the drawn level: each outlined object again, as a subtle edge and fill, only where the terrain marked it.
        if (std::ranges::any_of(OutlineTints, [](const uint32_t Tint) { return Tint != 0; }))
        {
            Renderer.SetStencilMode(EStencilMode::Outline);
            for (const FObjectSprite& Sprite : Sprites)
            {
                if (IsOutlined(Sprite))
                {
                    DrawObject(Sprite, OutlineTints[Sprite.ObjectIndex]);
                }
            }

            Renderer.SetStencilMode(EStencilMode::Off);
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

        // The port's bloom glows around the level's lights, under the messages and the panel.
        Renderer.Bloom();
        constexpr float DownDesaturate = 0.72f;
        constexpr float DownBrightness = 0.85f;
        const bool bLocalDown = Local.DownTimer.has_value();
        if (HitFlash > 0.f || bLocalDown)
        {
            constexpr float HitFlashMilliseconds = 250.f;
            Renderer.Aberrate(HitFlash, bLocalDown ? DownDesaturate : 0.f, bLocalDown ? DownBrightness : 1.f);
            HitFlash = std::max(0.f, HitFlash - float(DrawStepMilliseconds) / HitFlashMilliseconds);
        }

        Renderer.SetViewShift(0.f, 0.f);
        // The port's low-shield warning: a red glow pulses at the view's edges while the shield is nearly gone.
        if (Player && !DeathTimer && Inventory.Energy > 0.f && Inventory.ShieldMax > 0.f)
        {
            constexpr float LowShieldRatio = 0.2f;
            constexpr uint32_t PulseMilliseconds = 900;
            constexpr float EdgeLow = 0.15f;
            constexpr float EdgeHigh = 0.45f;
            constexpr uint32_t EdgeColor = 0xff2010;
            constexpr float TwoPi = 6.2831853f;
            if (Inventory.Shield / Inventory.ShieldMax <= LowShieldRatio)
            {
                const float Pulse = 0.5f - 0.5f * std::cos(float(ClockMilliseconds() % PulseMilliseconds) / float(PulseMilliseconds) * TwoPi);
                const float SheetSize = float(EdgeSheet.Frames.front().Width);
                Renderer.DrawSprite(EdgeSheet, 0, 0.f, 0.f, false, false, ESpriteBlend::Screen, GameViewWidth / SheetSize, ScreenHeight / SheetSize, UINT32_MAX,
                    ModulateColor(EdgeColor, GreyLevel(EdgeLow + (EdgeHigh - EdgeLow) * Pulse)));
            }
        }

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
            DrawHud(Panel->DrawShade(int(GameViewWidth), int(ScreenHeight)));
        }

        if (Panel && Player)
        {
            const std::vector<FRadarDot> Radar = FindRadarDots(*Level, Bodies, Player->Position, PlayerIndex, int(ScreenHeight));
            DrawHud(Panel->Draw(PanelValues(), Radar, int(GameViewWidth), int(ScreenHeight), Combat ? Combat->MiscRandom : NoMiscRandom));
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
            // The game behind the map blurs and darkens; a picture made for another view width is scaled into this one's box.
            constexpr uint32_t MapBackdropTint = 0x707078;
            Renderer.BlurView(MapBackdropTint);
            const FMapBox Box = LevelMapBox(*Level, GameViewWidth);
            const FSpriteFrame& Picture = MapSheet->Frames.front();
            const float PictureScale = Picture.Width == 0 ? 1.f : Box.Width / float(Picture.Width);
            Renderer.DrawSprite(*MapSheet, 0, Box.Left, Box.Top, false, false, ESpriteBlend::Opaque, PictureScale, PictureScale);
            const double ScaleX = Box.WorldWidth > 0.f ? double(Box.Width) / double(Box.WorldWidth) : 0.;
            const double ScaleY = Box.WorldHeight > 0.f ? double(Box.Height) / double(Box.WorldHeight) : 0.;
            const auto Icon = [&](const size_t Animation, const float X, const float Y)
            {
                const float IconX = Box.Left + float(TruncateLow(double(X - Box.WorldLeft) * ScaleX));
                const float IconY = Box.Top + float(TruncateLow(double(Y - Box.WorldTop) * ScaleY));
                if (const std::optional<FHudSprite> Sprite = Panel->DrawAnimation(Animation, IconX, IconY))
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

        if (Panel && !PageText.empty())
        {
            constexpr size_t PageFont = 3;
            DrawHud(Panel->DrawTypedPage(PageFont, PageText, PageTyped, int(GameViewWidth), int(ScreenHeight)));
        }

        if (DeathTimer && FailedGaf && FailedGaf->Animations.size() >= 2)
        {
            if (!FailedSheet)
            {
                FailedSheet = Renderer.CreateSpriteSheet(FailedGaf->Bitmaps);
            }

            const float CentreX = float(int32_t(GameViewWidth) >> 1);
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
            DrawHud(Panel->DrawHelp(int(GameViewWidth), int(ScreenHeight)));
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
                const float X = float((int32_t(GameViewWidth) - int32_t(Bitmap.Width)) / 2 - Bitmap.TrimX);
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
                        Renderer.DrawSprite(*WhiteSheet, 0, 0.f, float(Row), false, false, ESpriteBlend::Opaque, GameViewWidth, 1.f, UINT32_MAX, Black);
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
            const std::optional<FLevelEnd> EndUnderScreen = OverWorld([&]
            {
                if (std::exchange(bInventoryPending, false))
                {
                    RunInfoScreen(false, Backdrop);
                }

                if (std::exchange(bHelpPending, false) && !bWorldEndedUnderMenu)
                {
                    RunInfoScreen(true, Backdrop);
                }
            });
            if (EndUnderScreen)
            {
                return *EndUnderScreen;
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
                if (bPuppet && Local.DownTimer)
                {
                    Carried.reset();
                }
                else
                {
                    Carried = CarriedNow();
                }

                return FLevelEnd{ .Kind = ELevelEnd::Lift, .NextLevel = *NextLevel };
            }
        }
    }

    return FLevelEnd{};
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

    std::optional<std::filesystem::path> DataPath;
    std::string LevelPath = "underground\\t1u1";
    // Development aid: --start X,Y spawns the player at that world position.
    std::optional<std::pair<float, float>> Start;
    bool bVerifyGafs = false;
    bool bVerifyLevels = false;
    bool bVerifyGame = false;
    bool bVerifyIntro = false;
    // --level and --start skip the main menu at startup, --skipIntro only the intro before it.
    bool bSkipMenu = false;
    bool bSkipIntro = false;
    bool bWindowed = false;
    // Development aid: --dump-gaf PATH lists an archive GAF's animations with their frame counts and durations.
    std::optional<std::string> DumpGafPath;
    FCheats Cheats;
    // --host and --join: a co-op game over the network (Coop.md).
    bool bHostCoop = false;
    std::optional<std::string> JoinAddress;
    const std::array<std::pair<std::string_view, bool*>, 8> Switches = { {
        { "--host", &bHostCoop },
        { "--verify-gaf", &bVerifyGafs },
        { "--verify-levels", &bVerifyLevels },
        { "--verify-game", &bVerifyGame },
        { "--verify-intro", &bVerifyIntro },
        { "--skipintro", &bSkipIntro },
        { "--skip-intro", &bSkipIntro },
        { "--windowed", &bWindowed },
    } };
    for (size_t Index = 0; Index < Arguments.size(); ++Index)
    {
        const std::string& Argument = Arguments[Index];
        // A value never reads as an option, except --start's negative coordinates.
        const auto IsOption = [](const std::string& Text) { return Text.starts_with("--") || Text == "-h"; };
        const bool bHasValue = Index + 1 < Arguments.size() && !IsOption(Arguments[Index + 1]);
        const auto Switch = std::ranges::find(Switches, std::string_view(Argument), &std::pair<std::string_view, bool*>::first);
        if (Switch != Switches.end())
        {
            *Switch->second = true;
        }
        else if (bool FCheats::* const Cheat = CheatFlag(Argument))
        {
            Cheats.*Cheat = true;
        }
        else if (Argument == "--join")
        {
            if (!bHasValue || !Net::ParseAddress(Arguments[Index + 1]))
            {
                return Fail("--join takes the host's address, as 192.168.1.20 or 192.168.1.20:47210.");
            }

            JoinAddress = Arguments[++Index];
            bSkipMenu = true;
        }
        else if (Argument == "--dump-gaf" || Argument == "--level" || Argument == "--start")
        {
            if (!bHasValue)
            {
                return Fail(std::format("{} needs a value.", Argument));
            }

            const std::string& Value = Arguments[++Index];
            float X = 0.f;
            float Y = 0.f;
            if (Argument == "--dump-gaf")
            {
                DumpGafPath = Value;
            }
            else if (Argument == "--start" && std::sscanf(Value.c_str(), "%f,%f", &X, &Y) == 2)
            {
                Start = { X, Y };
                bSkipMenu = true;
            }
            else if (Argument == "--start")
            {
                return Fail("--start takes a world position as X,Y.");
            }
            else if (const std::optional<std::string> Level = LevelArgument(Value))
            {
                LevelPath = *Level;
                bSkipMenu = true;
            }
            else
            {
                std::string Message = std::format("--level takes a number from 1 to {}, a level id such as 2.3, or a path such as cave\\t2c1:", CampaignLevels.size());
                for (size_t Number = 0; Number < CampaignLevels.size(); ++Number)
                {
                    Message += std::format("\n  {:2}  {:<5} {}", Number + 1, CampaignLevels[Number].first, CampaignLevels[Number].second);
                }

                return Fail(Message);
            }
        }
        else if (IsOption(Argument) || Argument.starts_with("-"))
        {
            return Fail(std::format("Unknown option {}.", Args[Index + 1]));
        }
        else if (DataPath)
        {
            return Fail(std::format("Two game folders given: {} and {}.", DataPath->string(), Argument));
        }
        else
        {
            DataPath = Argument;
        }
    }

    const bool bDataPathGiven = DataPath.has_value();
    bool bRememberDataPath = bDataPathGiven;
    const std::filesystem::path GameFolderFile = UserDataDirectory() / "game-folder.txt";
    if (!DataPath)
    {
        const auto Directory = ExecutableDirectory();
        if (!Directory)
        {
            std::fprintf(stderr, "%s\n", Directory.error().c_str());
            return 1;
        }

        DataPath = *Directory / "vz-data.rsc";
        // An installed binary (such as /usr/bin from the Arch package) has no data beside it, so it uses the game folder last given on the command line or picked.
        if (std::error_code Error; !std::filesystem::exists(*DataPath, Error))
        {
            std::string Remembered;
            if (std::ifstream File(GameFolderFile); std::getline(File, Remembered) && !Remembered.empty())
            {
                DataPath = std::filesystem::path(std::u8string(Remembered.begin(), Remembered.end()));
            }
        }
    }
    else
    {
        std::error_code Error;
        if (std::filesystem::is_directory(*DataPath, Error))
        {
            *DataPath /= "vz-data.rsc";
        }
    }

    FResourceArchive Archive;
    // Without a path on the command line, the player picks the game folder until it holds the archive or they cancel.
    while (!Archive.Open(*DataPath))
    {
        const std::optional<std::filesystem::path> Picked = bDataPathGiven ? std::nullopt : PickFolder("Select the Vyruz folder (the one holding vz-data.rsc)");
        if (!Picked)
        {
            std::fprintf(stderr, "Cannot open %s. Pass the game folder holding vz-data.rsc once; later runs remember it.\n", DataPath->string().c_str());
            return 1;
        }

        DataPath = *Picked / "vz-data.rsc";
        bRememberDataPath = true;
    }

    if (bRememberDataPath)
    {
        std::error_code Error;
        std::filesystem::create_directories(GameFolderFile.parent_path(), Error);
        const std::u8string Absolute = std::filesystem::absolute(*DataPath, Error).u8string();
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
    if (bVerifyGafs)
    {
        // The slide show's archive, when it is there, takes the same Targa loader.
        size_t SlidesFailed = 0;
        const size_t SlidesDecoded = LoadSlides(DataPath->parent_path(), &SlidesFailed).size();
        std::printf("Slides: %zu decoded, %zu failed\n", SlidesDecoded, SlidesFailed);
        const int GafResult = VerifyGafs(Archive);
        return SlidesFailed != 0 ? 1 : GafResult;
    }
    if (bVerifyIntro)
    {
        return VerifyIntro(DataPath->parent_path());
    }
    if (DumpGafPath)
    {
        const std::optional<FObjectGaf> Gaf = LoadObjectGaf(Archive, *DumpGafPath);
        if (!Gaf)
        {
            std::fprintf(stderr, "Cannot decode %s\n", DumpGafPath->c_str());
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

        const std::optional<std::vector<uint8_t>> File = Archive.Read(*DumpGafPath);
        const std::optional<std::vector<Font::FFont>> Fonts = File ? Font::LoadFonts(*File) : std::nullopt;
        for (size_t Index = 0; Fonts && Index < Fonts->size(); ++Index)
        {
            const Font::FFont& Font = (*Fonts)[Index];
            std::printf("font %zu: flags %#x, advance %d, line %d, mode %u, alpha %#x, diffuse %#08x, specular %#08x\n", Index + 1, Font.Flags, Font.Advance,
                Font.LineHeight, Font.DrawMode, Font.Color.Alpha, Font.Color.Diffuse, Font.Color.Specular);
        }
        return 0;
    }
    if (bVerifyLevels)
    {
        return VerifyLevels(Archive);
    }
    if (bVerifyGame)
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

    if (bHostCoop && JoinAddress)
    {
        return Fail("--host and --join do not go together.");
    }

    FSettings Settings = LoadSettings(Archive, DataPath->parent_path());
    // Overlap audio device init and panel/menu GAF decoding with GLFW + Vulkan init on the main thread.
    std::expected<FPanel, std::string> Panel = std::unexpected(std::string("unloaded"));
    std::expected<FMenuArt, std::string> MenuArt = std::unexpected(std::string("unloaded"));
    FAudio Audio(Archive);
    bool bAudioOpened = false;
    std::jthread StartupThread([&]
    {
        if (FResourceArchive BgArchive; BgArchive.Open(*DataPath))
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

    if (!bWindowed)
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
    if (bHostCoop && JoinAddress)
    {
        return Fail("--host and --join do not go together.");
    }

    if (bHostCoop)
    {
        Coop = FCoopLink::Host(Net::DefaultPort, Settings.PlayerName);
        bSkipMenu = true;
    }
    else if (JoinAddress)
    {
        const std::optional<std::pair<std::string, uint16_t>> Address = Net::ParseAddress(*JoinAddress);
        Coop = Address ? FCoopLink::Join(Address->first, Address->second, Settings.PlayerName) : nullptr;
        bSkipMenu = true;
    }

    if ((bHostCoop || JoinAddress) && !Coop)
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

    GameFolder = DataPath->parent_path();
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
    bool bMenu = MenuArt && !bSkipMenu;
    // VzRun shows the story page (ShowStoryPage at 00447c80, read aloud, for up to 30 seconds), then plays the intro, before the main menu; --skipIntro skips both.
    if (bMenu && Panel && !bSkipIntro)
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

    if (bMenu && !bSkipIntro && FindIntro(DataPath->parent_path()))
    {
        PlayIntro(Window, Renderer, DataPath->parent_path());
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
    for (std::string Path = LevelPath;;)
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
            const EMenuChoice Choice = RunMainMenu(Window, Renderer, Archive, *MenuArt, Session, Settings, DataPath->parent_path(), Chosen, MenuCoop);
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
                Path = Restore ? Restore->LevelPath : LevelPath;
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
                Path = Choice == EMenuChoice::NewGame ? LevelPath : Chosen.LevelPath;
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
        const std::expected<FLevelEnd, std::string> End = RunLevel(Window, Renderer, Archive, Path, Start, Cheats, Carried, DebugLevels, Panel ? &*Panel : nullptr,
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
        Start.reset();
        // A demo always comes back to the menu.
        if (Demo && End && End->Kind != ELevelEnd::Quit)
        {
            Demo.reset();
            bMenu = MenuArt.has_value();
            Path = LevelPath;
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
            Path = LevelPath;
            Carried.reset();
        }
    }

    Renderer.Shutdown();
    glfwDestroyWindow(Window);
    glfwTerminate();
    return Result;
}
